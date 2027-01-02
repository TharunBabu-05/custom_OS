/* ctags engine (task 687); see ctags.h. Self-contained. */
#include "ctags.h"

enum token_type {
    T_END,
    T_IDENT,
    T_LPAREN,
    T_RPAREN,
    T_LBRACKET,
    T_RBRACKET,
    T_LBRACE,
    T_RBRACE,
    T_SEMI,
    T_COMMA,
    T_EQUAL,
    T_STAR,
    T_STRING,
    T_OTHER
};
enum keyword { K_NONE, K_TYPE, K_STRUCT, K_UNION, K_ENUM, K_TYPEDEF, K_ATTRIBUTE };
enum { GROUPS = 64, CONTEXTS = 64 };

struct token {
    enum token_type type;
    size_t at, bytes, line_start;
    unsigned line;
};

struct lexer {
    struct ct_index *index;
    const char *text;
    size_t bytes, at, line_start;
    unsigned line, file;
    bool line_begin;
    /* Open braces, and their count at each open #if, #ifdef or #ifndef. */
    unsigned braces, conditions, saved[32];
};

/* The declaration being read at file level or in a struct or union body. */
struct statement {
    bool typedef_seen, equal_seen, paren_seen, prev_name, prev_declarator, have_type, attribute_wait, have_last,
        have_func, have_inner, linkage;
    unsigned head_stage, group, blocked, attribute_depth;
    char head_kind, groups[GROUPS];
    struct token head, last, func, inner, prev;
};

/* A brace level: an aggregate body (A), an enum body (E), a function body
 * (F), an initializer or other block (I), or an extern "C" block (X), whose
 * contents are file level. */
struct context {
    char kind;
    unsigned nest, group;
    bool expect_name;
    struct statement outer;
};

struct scanner {
    struct lexer lex;
    bool overflow;
    unsigned depth;
    struct context contexts[CONTEXTS];
    struct statement statement;
};

static bool name_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$'; }
static bool name_char(char c) { return name_start(c) || (c >= '0' && c <= '9'); }
static bool blank(char c) { return c == ' ' || c == '\t' || c == '\f' || c == '\v' || c == '\r'; }

static bool same(const char *text, size_t bytes, const char *word)
{
    size_t i = 0;
    for (; i < bytes; ++i) {
        if (text[i] != word[i]) { return false; }
    }
    return !word[i];
}

static enum keyword keyword(const char *text, size_t bytes)
{
    static const char *const types[] = {
        "auto",
        "break",
        "case",
        "char",
        "const",
        "continue",
        "default",
        "do",
        "double",
        "else",
        "extern",
        "float",
        "for",
        "goto",
        "if",
        "inline",
        "int",
        "long",
        "register",
        "restrict",
        "return",
        "short",
        "signed",
        "sizeof",
        "static",
        "switch",
        "unsigned",
        "void",
        "volatile",
        "while",
        "_Bool",
        "_Complex",
        "_Imaginary",
        "_Atomic",
        "_Noreturn",
        "_Thread_local",
        "_Static_assert",
        "_Generic",
        "__inline",
        "__inline__",
        "__restrict",
        "__restrict__",
        "__const",
        "__volatile__",
        "__extension__",
        "__typeof__",
        "typeof",
        "_Alignof"};
    static const char *const attributes[] = {"__attribute__", "__attribute", "__declspec", "_Alignas",
                                             "alignas",       "__asm__",     "__asm",      "asm"};
    if (same(text, bytes, "struct")) { return K_STRUCT; }
    if (same(text, bytes, "union")) { return K_UNION; }
    if (same(text, bytes, "enum")) { return K_ENUM; }
    if (same(text, bytes, "typedef")) { return K_TYPEDEF; }
    for (size_t i = 0; i < sizeof(attributes) / sizeof(attributes[0]); ++i) {
        if (same(text, bytes, attributes[i])) { return K_ATTRIBUTE; }
    }
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        if (same(text, bytes, types[i])) { return K_TYPE; }
    }
    return K_NONE;
}

/* Keywords that name a type, after which an identifier is a declarator. */
static bool type_specifier(const char *text, size_t bytes)
{
    static const char *const words[] = {"char",     "short",      "int",    "long",      "float",
                                        "double",   "void",       "signed", "unsigned",  "_Bool",
                                        "_Complex", "_Imaginary", "typeof", "__typeof__"};
    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        if (same(text, bytes, words[i])) { return true; }
    }
    return false;
}

static char *reserve(struct ct_index *index, size_t bytes, unsigned *offset)
{
    if (index->full || bytes > CT_POOL - index->used) {
        index->full = true;
        return 0;
    }
    *offset = (unsigned)index->used;
    index->used += bytes;
    return index->pool + *offset;
}

/* Records a tag whose name is token t; the pattern is t's whole line. */
static void add_tag(struct lexer *lex, const struct token *t, char kind)
{
    struct ct_index *index = lex->index;
    if (index->full) { return; }
    if (index->count == CT_TAGS) {
        index->full = true;
        return;
    }
    size_t end = t->line_start;
    size_t escapes = 0;
    while (end < lex->bytes && lex->text[end] != '\n') {
        escapes += lex->text[end] == '\\' || lex->text[end] == '/';
        ++end;
    }
    while (end > t->line_start && lex->text[end - 1] == '\r') { --end; }
    struct ct_tag *tag = &index->tags[index->count];
    char *name = reserve(index, t->bytes, &tag->name);
    char *pattern = name ? reserve(index, end - t->line_start + escapes, &tag->pattern) : 0;
    if (!pattern) { return; }
    for (size_t i = 0; i < t->bytes; ++i) { name[i] = lex->text[t->at + i]; }
    size_t out = 0;
    for (size_t i = t->line_start; i < end; ++i) {
        char c = lex->text[i];
        if (c == '\\' || c == '/') { pattern[out++] = '\\'; }
        pattern[out++] = c;
    }
    tag->name_bytes = (unsigned)t->bytes;
    tag->pattern_bytes = (unsigned)out;
    tag->file = lex->file;
    tag->line = t->line;
    tag->kind = kind;
    ++index->count;
}

static void newline(struct lexer *lex)
{
    ++lex->at;
    ++lex->line;
    lex->line_start = lex->at;
    lex->line_begin = true;
}

/* Skips a block comment that starts at lex->at. */
static void skip_block_comment(struct lexer *lex)
{
    lex->at += 2;
    while (lex->at < lex->bytes) {
        if (lex->text[lex->at] == '*' && lex->at + 1 < lex->bytes && lex->text[lex->at + 1] == '/') {
            lex->at += 2;
            return;
        }
        if (lex->text[lex->at] == '\n') {
            bool begin = lex->line_begin;
            newline(lex);
            lex->line_begin = begin;
        } else {
            ++lex->at;
        }
    }
}

/* Skips a string or character literal; a newline ends an unterminated one. */
static void skip_literal(struct lexer *lex)
{
    char quote = lex->text[lex->at++];
    while (lex->at < lex->bytes && lex->text[lex->at] != quote && lex->text[lex->at] != '\n') {
        if (lex->text[lex->at] == '\\' && lex->at + 1 < lex->bytes) {
            if (lex->text[lex->at + 1] == '\n') {
                ++lex->at;
                newline(lex);
                continue;
            }
            ++lex->at;
        }
        ++lex->at;
    }
    if (lex->at < lex->bytes && lex->text[lex->at] == quote) { ++lex->at; }
}

/* Skips blanks, escaped newlines and block comments within one logical
 * line. */
static void skip_line_blanks(struct lexer *lex)
{
    while (lex->at < lex->bytes) {
        char c = lex->text[lex->at];
        if (blank(c)) {
            ++lex->at;
        } else if (c == '\\' && lex->at + 1 < lex->bytes &&
                   (lex->text[lex->at + 1] == '\n' ||
                    (lex->text[lex->at + 1] == '\r' && lex->at + 2 < lex->bytes && lex->text[lex->at + 2] == '\n'))) {
            lex->at += lex->text[lex->at + 1] == '\r' ? 2 : 1;
            newline(lex);
        } else if (c == '/' && lex->at + 1 < lex->bytes && lex->text[lex->at + 1] == '*') {
            skip_block_comment(lex);
        } else {
            return;
        }
    }
}

/* Skips the rest of a logical line, including a line comment. */
static void skip_logical_line(struct lexer *lex)
{
    while (lex->at < lex->bytes) {
        char c = lex->text[lex->at];
        if (c == '\n') { return; }
        if (c == '\\' && lex->at + 1 < lex->bytes &&
            (lex->text[lex->at + 1] == '\n' || lex->text[lex->at + 1] == '\r')) {
            skip_line_blanks(lex);
            if (lex->at < lex->bytes && lex->text[lex->at] == '\\') { ++lex->at; }
        } else if (c == '/' && lex->at + 1 < lex->bytes && lex->text[lex->at + 1] == '*') {
            skip_block_comment(lex);
        } else if (c == '/' && lex->at + 1 < lex->bytes && lex->text[lex->at + 1] == '/') {
            lex->at += 2;
            while (lex->at < lex->bytes && lex->text[lex->at] != '\n') {
                if (lex->text[lex->at] == '\\' && lex->at + 1 < lex->bytes && lex->text[lex->at + 1] == '\n') {
                    ++lex->at;
                    newline(lex);
                } else {
                    ++lex->at;
                }
            }
        } else if (c == '"' || c == '\'') {
            skip_literal(lex);
        } else {
            ++lex->at;
        }
    }
}

static size_t read_name(struct lexer *lex)
{
    size_t start = lex->at;
    while (lex->at < lex->bytes && name_char(lex->text[lex->at])) { ++lex->at; }
    return lex->at - start;
}

/* Reads the directive name after '#' on the current line. */
static size_t directive(struct lexer *lex, size_t *start)
{
    skip_line_blanks(lex);
    *start = lex->at;
    return read_name(lex);
}

/* Skips the lines of a conditional group up to its #endif, or also to an
 * #else or #elif unless to_endif. True when it stopped at #else or #elif. */
static bool skip_group(struct lexer *lex, bool to_endif)
{
    unsigned nest = 0;
    bool branch = false;
    while (lex->at < lex->bytes) {
        skip_logical_line(lex);
        if (lex->at >= lex->bytes) { break; }
        newline(lex);
        skip_line_blanks(lex);
        if (lex->at >= lex->bytes || lex->text[lex->at] != '#') { continue; }
        ++lex->at;
        size_t start, bytes = directive(lex, &start);
        const char *name = lex->text + start;
        if (same(name, bytes, "if") || same(name, bytes, "ifdef") || same(name, bytes, "ifndef")) {
            ++nest;
        } else if (same(name, bytes, "endif")) {
            if (!nest--) { break; }
        } else if (!nest && !to_endif && (same(name, bytes, "else") || same(name, bytes, "elif"))) {
            branch = true;
            break;
        }
    }
    skip_logical_line(lex);
    return branch;
}

static void push_condition(struct lexer *lex)
{
    if (lex->conditions < 32) { lex->saved[lex->conditions] = lex->braces; }
    ++lex->conditions;
}

/* Handles a directive. Like Exuberant ctags, it follows #if 0 groups' other
 * branches only, and skips the #else and #elif branches of a group whose
 * first branch left braces unbalanced, as in
 *     #if A
 *     int f(void) {
 *     #else
 *     int f(int x) {
 *     #endif */
static void preprocessor(struct lexer *lex)
{
    ++lex->at;
    size_t start, bytes = directive(lex, &start);
    const char *name = lex->text + start;
    if (same(name, bytes, "define")) {
        skip_line_blanks(lex);
        struct token t = {T_IDENT, lex->at, 0, lex->line_start, lex->line};
        if (lex->at < lex->bytes && name_start(lex->text[lex->at])) {
            t.bytes = read_name(lex);
            add_tag(lex, &t, 'd');
        }
    } else if (same(name, bytes, "if")) {
        skip_line_blanks(lex);
        if (lex->at < lex->bytes && lex->text[lex->at] == '0' &&
            (lex->at + 1 == lex->bytes || !name_char(lex->text[lex->at + 1]))) {
            ++lex->at;
            skip_line_blanks(lex);
            if (lex->at == lex->bytes || lex->text[lex->at] == '\n' ||
                (lex->text[lex->at] == '/' && lex->at + 1 < lex->bytes && lex->text[lex->at + 1] == '/')) {
                if (skip_group(lex, false)) { push_condition(lex); }
                return;
            }
        }
        push_condition(lex);
    } else if (same(name, bytes, "ifdef") || same(name, bytes, "ifndef")) {
        push_condition(lex);
    } else if (same(name, bytes, "else") || same(name, bytes, "elif")) {
        unsigned at = lex->conditions - 1;
        if (lex->conditions && at < 32 && lex->saved[at] != lex->braces) {
            (void)skip_group(lex, true);
            --lex->conditions;
            return;
        }
    } else if (same(name, bytes, "endif")) {
        lex->conditions -= lex->conditions > 0;
    }
    skip_logical_line(lex);
}

static struct token next_token(struct lexer *lex)
{
    for (;;) {
        if (lex->at >= lex->bytes) { return (struct token){T_END, lex->at, 0, lex->line_start, lex->line}; }
        char c = lex->text[lex->at];
        char d = lex->at + 1 < lex->bytes ? lex->text[lex->at + 1] : 0;
        if (c == '\n') {
            newline(lex);
        } else if (blank(c)) {
            ++lex->at;
        } else if (c == '\\' && (d == '\n' || d == '\r')) {
            skip_line_blanks(lex);
            if (lex->at < lex->bytes && lex->text[lex->at] == '\\') { ++lex->at; }
        } else if (c == '/' && d == '*') {
            skip_block_comment(lex);
        } else if (c == '/' && d == '/') {
            skip_logical_line(lex);
        } else if (c == '#' && lex->line_begin) {
            preprocessor(lex);
        } else if (c == '"' || c == '\'') {
            lex->line_begin = false;
            size_t start = lex->at;
            skip_literal(lex);
            return (struct token){T_STRING, start, lex->at - start, lex->line_start, lex->line};
        } else {
            lex->line_begin = false;
            struct token t = {T_OTHER, lex->at, 1, lex->line_start, lex->line};
            if (name_start(c)) {
                t.type = T_IDENT;
                t.bytes = read_name(lex);
                return t;
            }
            if (c >= '0' && c <= '9') {
                while (lex->at < lex->bytes && (name_char(lex->text[lex->at]) || lex->text[lex->at] == '.')) {
                    ++lex->at;
                }
                return t;
            }
            ++lex->at;
            static const char singles[] = "()[]{};,=*";
            static const enum token_type types[] = {T_LPAREN, T_RPAREN, T_LBRACKET, T_RBRACKET, T_LBRACE,
                                                    T_RBRACE, T_SEMI,   T_COMMA,    T_EQUAL,    T_STAR};
            for (unsigned i = 0; singles[i]; ++i) {
                if (c == singles[i]) { t.type = types[i]; }
            }
            if (t.type == T_LBRACE) { ++lex->braces; }
            if (t.type == T_RBRACE) { lex->braces -= lex->braces > 0; }
            /* Compound assignments and comparisons are not '=' or '*'. */
            static const char assigners[] = "=<>!+-*/%&|^";
            for (unsigned i = 0; d == '=' && assigners[i]; ++i) {
                if (c == assigners[i]) {
                    t.type = T_OTHER;
                    ++lex->at;
                    break;
                }
            }
            return t;
        }
    }
}

static void reset_declarator(struct statement *s)
{
    s->have_last = s->have_func = s->have_inner = s->paren_seen = s->equal_seen = false;
    s->head_stage = 0;
    s->prev_name = false;
}

static void reset_statement(struct statement *s) { *s = (struct statement){0}; }

static void push_group(struct statement *s, char kind)
{
    if (s->group < GROUPS) { s->groups[s->group] = kind; }
    if (kind != 'G' || s->group >= GROUPS) { ++s->blocked; }
    ++s->group;
}

static void pop_group(struct statement *s)
{
    if (!s->group) { return; }
    --s->group;
    if ((s->group >= GROUPS || s->groups[s->group] != 'G') && s->blocked) { --s->blocked; }
}

static void emit_typedef(struct scanner *sc)
{
    struct statement *s = &sc->statement;
    if (s->have_inner) {
        add_tag(&sc->lex, &s->inner, 't');
    } else if (s->have_last) {
        add_tag(&sc->lex, &s->last, 't');
    }
}

static bool push_context(struct scanner *sc, char kind)
{
    if (sc->depth == CONTEXTS) {
        sc->overflow = true;
        return false;
    }
    struct context *c = &sc->contexts[sc->depth++];
    *c = (struct context){.kind = kind, .expect_name = true, .outer = sc->statement};
    c->outer.head_stage = 0;
    c->outer.prev_name = false;
    reset_statement(&sc->statement);
    return true;
}

/* A token inside an enum body. */
static void enum_token(struct scanner *sc, struct context *c, const struct token *t)
{
    if (c->nest) {
        c->nest += t->type == T_LBRACE;
        c->nest -= t->type == T_RBRACE;
        return;
    }
    switch (t->type) {
        case T_IDENT:
            if (c->expect_name && !c->group && keyword(sc->lex.text + t->at, t->bytes) == K_NONE) {
                add_tag(&sc->lex, t, 'e');
            }
            c->expect_name = false;
            break;
        case T_LPAREN:
        case T_LBRACKET: ++c->group; break;
        case T_RPAREN:
        case T_RBRACKET: c->group -= c->group > 0; break;
        case T_COMMA: c->expect_name = !c->group; break;
        case T_LBRACE: ++c->nest; break;
        case T_RBRACE:
            sc->statement = c->outer;
            --sc->depth;
            break;
        default: c->expect_name = false; break;
    }
}

/* A token of a declaration at file level or in a struct or union body. */
static void declaration_token(struct scanner *sc, const struct token *t)
{
    struct statement *s = &sc->statement;
    const char *text = sc->lex.text + t->at;
    if (s->attribute_depth) {
        s->attribute_depth += t->type == T_LPAREN;
        s->attribute_depth -= t->type == T_RPAREN;
        return;
    }
    if (s->attribute_wait) {
        s->attribute_wait = false;
        if (t->type == T_LPAREN) {
            s->attribute_depth = 1;
            return;
        }
    }
    bool name = false;
    switch (t->type) {
        case T_IDENT: {
            enum keyword k = keyword(text, t->bytes);
            if (k == K_ATTRIBUTE) {
                s->attribute_wait = true;
                return;
            }
            if (!s->group) {
                if (s->head_stage == 1 && k == K_NONE) {
                    s->head = *t;
                    s->head_stage = 2;
                    return;
                }
                s->head_stage = 0;
                if (k == K_STRUCT || k == K_UNION || k == K_ENUM) {
                    s->head_kind = k == K_STRUCT ? 's' : k == K_UNION ? 'u' : 'g';
                    s->head_stage = 1;
                    s->have_type = true;
                    s->prev_name = false;
                    return;
                }
                if (k == K_TYPEDEF) { s->typedef_seen = true; }
                if (k == K_TYPE && type_specifier(text, t->bytes)) { s->have_type = true; }
                if (k == K_NONE) {
                    s->last = *t;
                    s->have_last = true;
                    /* The first name without a type keyword before it is a type. */
                    s->prev_declarator = s->have_type;
                    s->have_type = true;
                }
            } else if (!s->blocked && k == K_NONE && !s->have_inner) {
                s->inner = *t;
                s->have_inner = true;
            }
            name = k == K_NONE;
            break;
        }
        case T_LPAREN: {
            /* After a declarator name or ')' a parenthesis holds parameters;
         * otherwise it groups a declarator, as in bool (*write)(void). */
            bool parameters = s->prev.type == T_RPAREN || (s->prev_name && (s->group ? true : s->prev_declarator));
            if (!s->group) {
                s->head_stage = 0;
                if (!s->paren_seen && parameters && s->prev_name) {
                    s->func = s->prev;
                    s->have_func = true;
                }
                s->paren_seen = true;
            }
            push_group(s, parameters ? 'P' : 'G');
            break;
        }
        case T_LBRACKET:
            s->head_stage = 0;
            push_group(s, 'B');
            break;
        case T_RPAREN:
        case T_RBRACKET: pop_group(s); break;
        case T_EQUAL:
            if (!s->group) { s->equal_seen = true; }
            s->head_stage = 0;
            break;
        case T_COMMA:
            if (!s->group) {
                if (s->typedef_seen) { emit_typedef(sc); }
                reset_declarator(s);
                s->prev = *t;
                return;
            }
            break;
        case T_SEMI:
            if (!s->group) {
                if (s->typedef_seen) { emit_typedef(sc); }
                reset_statement(s);
                return;
            }
            break;
        case T_LBRACE:
            if (sc->depth == CONTEXTS) {
                sc->overflow = true;
                return;
            }
            bool file_level = !sc->depth || sc->contexts[sc->depth - 1].kind == 'X';
            if (s->prev.type == T_STRING && s->linkage && !s->group) {
                if (push_context(sc, 'X')) { sc->contexts[sc->depth - 1].outer = (struct statement){0}; }
            } else if (s->head_stage && !s->group) {
                char kind = s->head_kind;
                if (s->head_stage == 2) { add_tag(&sc->lex, &s->head, kind); }
                (void)push_context(sc, kind == 'g' ? 'E' : 'A');
            } else if (s->group || s->equal_seen) {
                (void)push_context(sc, 'I');
            } else {
                if (file_level && s->paren_seen && !s->typedef_seen && (s->have_func || s->have_inner)) {
                    add_tag(&sc->lex, s->have_func ? &s->func : &s->inner, 'f');
                }
                if (push_context(sc, file_level ? 'F' : 'I')) {
                    sc->contexts[sc->depth - 1].outer = (struct statement){0};
                }
            }
            return;
        case T_RBRACE:
            if (sc->depth) {
                sc->statement = sc->contexts[--sc->depth].outer;
            } else {
                reset_statement(s);
            }
            return;
        case T_STRING:
            /* extern "C" { */
            s->linkage =
                !s->group && s->prev.type == T_IDENT && same(sc->lex.text + s->prev.at, s->prev.bytes, "extern");
            s->head_stage = 0;
            break;
        default: s->head_stage = 0; break;
    }
    s->prev_name = name;
    s->prev = *t;
}

static void scan_token(struct scanner *sc, const struct token *t)
{
    struct context *c = sc->depth ? &sc->contexts[sc->depth - 1] : 0;
    if (!c || c->kind == 'A' || c->kind == 'X') {
        declaration_token(sc, t);
    } else if (c->kind == 'E') {
        enum_token(sc, c, t);
    } else if (t->type == T_LBRACE) {
        ++c->nest;
    } else if (t->type == T_RBRACE) {
        if (c->nest) {
            --c->nest;
        } else {
            sc->statement = c->outer;
            --sc->depth;
        }
    }
}

void ct_init(struct ct_index *index)
{
    index->count = 0;
    index->used = 0;
    index->full = false;
}

bool ct_scan(struct ct_index *index, const char *file, const char *text, size_t bytes)
{
    static struct scanner sc;
    sc = (struct scanner){.lex = {.index = index, .text = text, .bytes = bytes, .line = 1, .line_begin = true}};
    size_t file_bytes = 0;
    while (file[file_bytes]) { ++file_bytes; }
    char *copy = reserve(index, file_bytes + 1, &sc.lex.file);
    if (!copy) { return false; }
    for (size_t i = 0; i <= file_bytes; ++i) { copy[i] = file[i]; }
    /* Nesting deeper than CONTEXTS braces ends the scan of this file. */
    for (struct token t; !sc.overflow && (t = next_token(&sc.lex)).type != T_END && !index->full;) {
        scan_token(&sc, &t);
    }
    return !index->full;
}

static int compare_bytes(const char *a, size_t a_bytes, const char *b, size_t b_bytes)
{
    for (size_t i = 0; i < a_bytes && i < b_bytes; ++i) {
        if (a[i] != b[i]) { return (unsigned char)a[i] < (unsigned char)b[i] ? -1 : 1; }
    }
    return a_bytes < b_bytes ? -1 : a_bytes > b_bytes;
}

static size_t text_bytes(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static int compare_tags(const struct ct_index *index, unsigned left, unsigned right)
{
    const struct ct_tag *a = &index->tags[left], *b = &index->tags[right];
    int order = compare_bytes(index->pool + a->name, a->name_bytes, index->pool + b->name, b->name_bytes);
    if (!order) {
        const char *fa = index->pool + a->file, *fb = index->pool + b->file;
        order = compare_bytes(fa, text_bytes(fa), fb, text_bytes(fb));
    }
    if (!order) { order = a->line < b->line ? -1 : a->line > b->line ? 1 : left < right ? -1 : left > right; }
    return order;
}

static void sift(struct ct_index *index, unsigned root, unsigned count)
{
    for (unsigned child; (child = 2 * root + 1) < count; root = child) {
        if (child + 1 < count && compare_tags(index, index->order[child], index->order[child + 1]) < 0) { ++child; }
        if (compare_tags(index, index->order[root], index->order[child]) >= 0) { return; }
        unsigned swap = index->order[root];
        index->order[root] = index->order[child];
        index->order[child] = swap;
    }
}

static bool put(ct_write write, void *context, const char *text) { return write(context, text, text_bytes(text)); }

bool ct_emit(struct ct_index *index, bool numbers, ct_write write, void *context)
{
    unsigned n = index->count;
    for (unsigned i = 0; i < n; ++i) { index->order[i] = i; }
    for (unsigned i = n / 2; i-- > 0;) { sift(index, i, n); }
    for (unsigned end = n; end > 1; --end) {
        unsigned swap = index->order[0];
        index->order[0] = index->order[end - 1];
        index->order[end - 1] = swap;
        sift(index, 0, end - 1);
    }
    if (!put(write, context, "!_TAG_FILE_FORMAT\t2\t/extended format; --format=1 will not append ;\" to lines/\n") ||
        !put(write, context, "!_TAG_FILE_SORTED\t1\t/0=unsorted, 1=sorted, 2=foldcase/\n") ||
        !put(write, context, "!_TAG_PROGRAM_NAME\tutags\t//\n")) {
        return false;
    }
    for (unsigned i = 0; i < n; ++i) {
        const struct ct_tag *tag = &index->tags[index->order[i]];
        char number[16], tail[4] = {'\t', tag->kind, '\n', 0};
        unsigned at = sizeof(number);
        number[--at] = 0;
        for (unsigned v = tag->line; at == sizeof(number) - 1 || v; v /= 10) { number[--at] = (char)('0' + v % 10); }
        if (!write(context, index->pool + tag->name, tag->name_bytes) || !put(write, context, "\t") ||
            !put(write, context, index->pool + tag->file) || !put(write, context, "\t")) {
            return false;
        }
        bool ok = numbers ? put(write, context, number + at)
                          : put(write, context, "/^") &&
                write(context, index->pool + tag->pattern, tag->pattern_bytes) && put(write, context, "$/");
        if (!ok || !put(write, context, ";\"") || !put(write, context, tail)) { return false; }
    }
    return true;
}
