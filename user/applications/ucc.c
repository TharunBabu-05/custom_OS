#include "native_object.h"
#include "ucc_preprocess.h"

int ucc_integer(char *, long *, int *);

enum {
    WORD = 256,
    INTEGER,
    STRING,
    EQ,
    NE,
    LE,
    GE,
    AND,
    OR,
    SHL,
    SHR,
    ARROW,
    FUNCTIONS = 64,
    CALLS = 512,
    LOCALS = 48,
    MAX_DEPTH = 48,
    NAME = 32,
    LOCAL_REGS = 6,
    TEMP_REGS = 4,
    SAVED_REGS = LOCAL_REGS + TEMP_REGS,
    STRUCTS = 32,
    FIELDS = 16,
    PARAMS = 8,
    TYPED_FRAME = 32768,
    ENUM_TAGS = 32,
    ENUM_VALUES = 128,
    CALLABLES = 32,
    GOTO_LABELS = 64
};
enum { TYPE_INT, TYPE_CHAR, TYPE_VOID, TYPE_LONG, TYPE_STRUCT };
struct type {
    unsigned short base, array;
    unsigned char pointer, callable;
};
struct callable {
    struct type result, parameters[PARAMS];
    unsigned count;
};
struct member {
    char name[NAME];
    struct type type;
    unsigned offset;
};
struct record {
    char name[NAME];
    struct member member[FIELDS];
    unsigned count, size, alignment;
    bool union_type;
};
struct token {
    const char *text;
    size_t size;
    uint32_t value;
    int kind;
    unsigned line;
};
struct function {
    char name[NAME];
    size_t at;
    unsigned argc;
    bool defined, signature;
    struct type result, parameter[PARAMS];
};
struct call {
    size_t at;
    unsigned fn, argc, line;
    bool address;
};
struct local {
    char name[NAME];
    unsigned depth, offset;
    struct type type;
};
struct break_scope {
    struct break_scope *outer;
    uint32_t head;
};
struct goto_label {
    char name[NAME];
    uint32_t head;
    size_t offset;
};
struct compiler {
    struct native_image image;
    struct obj_output object;
    uint16_t lines[NATIVE_SECTION_MAX / 4];
    struct function functions[FUNCTIONS];
    struct call calls[CALLS];
    struct local locals[LOCALS];
    struct record records[STRUCTS];
    struct callable callables[CALLABLES];
    struct goto_label labels[GOTO_LABELS];
    char enum_tags[ENUM_TAGS][NAME];
    struct {
        char name[NAME];
        uint32_t value;
    } enums[ENUM_VALUES];
    struct type type, return_type;
    struct break_scope *breaks;
    struct token token;
    const char *p, *error;
    uint32_t known_value;
    unsigned line, error_line, function_count, call_count, local_count, scope, depth, live_temps;
    unsigned record_count, frame_used, enum_count, enum_tag_count, callable_count;
    unsigned frame_peak, label_count;
    uint32_t return_head;
    bool relocatable, optimize, known, returns, extended, lvalue;
};

struct mark {
    size_t text, ro;
    unsigned calls, relocs, symbols;
};
static struct mark mark(const struct compiler *c)
{
    return (struct mark){
        c->image.size[NATIVE_TEXT], c->image.size[NATIVE_RO], c->call_count, c->object.relocs, c->object.symbols};
}

static void rewind_code(struct compiler *c, struct mark point)
{
    c->image.size[NATIVE_TEXT] = point.text;
    c->image.size[NATIVE_RO] = point.ro;
    c->call_count = point.calls;
    c->object.relocs = point.relocs;
    c->object.symbols = point.symbols;
}

static bool fail(struct compiler *c, const char *message)
{
    if (!c->error) {
        c->error = message;
        c->error_line = c->token.line;
    }
    return false;
}

static void next(struct compiler *c)
{
    const char *p = c->p;
    for (;;) {
        if (isspace(*p)) {
            if (*p++ == '\n') { ++c->line; }
        } else if (p[0] == '/' && p[1] == '/') {
            while (*p && *p != '\n') { ++p; }
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) {
                if (*p++ == '\n') { ++c->line; }
            }
            if (!*p) {
                fail(c, "unterminated comment");
                break;
            }
            p += 2;
        } else {
            break;
        }
    }
    struct token t = {.text = p, .line = c->line, .kind = (unsigned char)*p};
    if (!*p) {
        c->token = t;
        c->p = p;
        return;
    }
    if (isalpha(*p) || *p == '_') {
        t.kind = WORD;
        while (isalnum(*p) || *p == '_') { ++p; }
    } else if (isdigit(*p)) {
        long value;
        int consumed;
        int status = ucc_integer((char *)p, &value, &consumed);
        p += consumed;
        t.value = (uint32_t)value;
        if (status == 2) { fail(c, "integer literal exceeds 32 bits"); }
        if (status == 1 || isalnum(*p) || *p == '_') { fail(c, "invalid integer literal"); }
        t.kind = INTEGER;
    } else if (*p == '\'') {
        ++p;
        if (!*p || *p == '\n' || *p == '\'') {
            fail(c, "invalid character literal");
        } else {
            t.value = (unsigned char)*p++;
            if (t.value == '\\' && *p) {
                t.value = (unsigned char)*p++;
                if (t.value == 'n') {
                    t.value = '\n';
                } else if (t.value == 'r') {
                    t.value = '\r';
                } else if (t.value == 't') {
                    t.value = '\t';
                } else if (t.value == '0') {
                    t.value = 0;
                }
            }
        }
        if (*p == '\'') {
            ++p;
        } else {
            fail(c, "unterminated character literal");
        }
        t.kind = INTEGER;
    } else if (*p == '"') {
        t.kind = STRING;
        ++p;
        while (*p && *p != '\n' && *p != '"') {
            if (*p == '\\' && p[1] && p[1] != '\n') { ++p; }
            ++p;
        }
        if (*p == '"') {
            ++p;
        } else {
            fail(c, "unterminated string");
        }
    } else {
        static const char *const pairs[] = {"==", "!=", "<=", ">=", "&&", "||", "<<", ">>", "->"};
        for (unsigned i = 0; i < sizeof(pairs) / sizeof(*pairs); ++i) {
            if (!strncmp(p, pairs[i], 2)) {
                t.kind = EQ + (int)i;
                ++p;
                break;
            }
        }
        ++p;
    }
    t.size = (size_t)(p - t.text);
    c->p = p;
    c->token = t;
}

static bool keyword(const struct compiler *c, const char *word)
{ return c->token.kind == WORD && strlen(word) == c->token.size && !memcmp(c->token.text, word, c->token.size); }

static bool take(struct compiler *c, int kind)
{
    if (c->token.kind != kind) { return false; }
    next(c);
    return true;
}

static bool need(struct compiler *c, int kind) { return take(c, kind) || fail(c, "unexpected token"); }

static bool name_token(struct compiler *c, char name[NAME])
{
    if (c->token.kind != WORD || c->token.size >= NAME || keyword(c, "int") || keyword(c, "void") ||
        keyword(c, "return") || keyword(c, "if") || keyword(c, "else") || keyword(c, "while") || keyword(c, "char") ||
        keyword(c, "long") || keyword(c, "struct") || keyword(c, "union") || keyword(c, "switch") ||
        keyword(c, "case") || keyword(c, "default") || keyword(c, "break") || keyword(c, "goto")) {
        return fail(c, "expected identifier");
    }
    memcpy(name, c->token.text, c->token.size);
    name[c->token.size] = 0;
    next(c);
    return true;
}

static size_t here(const struct compiler *c) { return c->image.size[NATIVE_TEXT]; }

static bool emit(struct compiler *c, uint32_t code)
{
    size_t at = here(c);
    if (!native_insn(&c->image, code)) { return fail(c, "generated text is too large"); }
    c->lines[at / 4] = (uint16_t)c->token.line;
    return true;
}

static bool literal(struct compiler *c, unsigned reg, bool wide, uint64_t value)
{
    size_t at = here(c);
    if (!native_mov(&c->image, reg, wide, value)) { return fail(c, "generated text is too large"); }
    for (; at < here(c); at += 4) { c->lines[at / 4] = (uint16_t)c->token.line; }
    return true;
}

static bool branch(struct compiler *c, size_t at, size_t dest, uint32_t code, unsigned bits, unsigned shift)
{
    uint32_t field;
    if (!native_relative((int64_t)dest - (int64_t)at, bits, 2, &field)) { return fail(c, "branch out of range"); }
    dev_le(c->image.data[NATIVE_TEXT] + at, code | field << shift, 4);
    return true;
}

static bool jump(struct compiler *c, size_t at, size_t dest) { return branch(c, at, dest, 0x14000000U, 26, 0); }

static bool condition(struct compiler *c, size_t at, size_t dest, bool nonzero)
{ return branch(c, at, dest, nonzero ? 0x35000000U : 0x34000000U, 19, 5); }

static bool push(struct compiler *c) { return emit(c, 0xb81f0fe0U); } /* str w0,[sp,#-16]! */
static bool pop(struct compiler *c, unsigned reg) { return emit(c, 0xb84107e0U | reg); } /* ldr wN,[sp],#16 */
static bool mov_reg(struct compiler *c, unsigned to, unsigned from)
{ return to == from || emit(c, 0x2a0003e0U | from << 16 | to); }
static bool local_load(struct compiler *c, unsigned slot)
{ return c->optimize && slot < LOCAL_REGS ? mov_reg(c, 0, 19 + slot) : emit(c, 0xb94003a0U | slot << 10); }
static bool local_store(struct compiler *c, unsigned slot, unsigned reg)
{ return c->optimize && slot < LOCAL_REGS ? mov_reg(c, 19 + slot, reg) : emit(c, 0xb90003a0U | slot << 10 | reg); }

static bool known_literal(struct compiler *c, uint32_t value)
{
    c->known = true;
    c->known_value = value;
    return literal(c, 0, false, value);
}

static bool add_reloc(struct compiler *c, unsigned index, unsigned type, int64_t addend)
{
    if (c->object.relocs == OBJ_RELOCS) { return fail(c, "too many relocations"); }
    c->object.reloc[c->object.relocs++] =
        (struct obj_reloc){(uint32_t)here(c), (uint16_t)index, (uint16_t)type, NATIVE_TEXT, addend};
    return true;
}

static int lookup_local(const struct compiler *c, const char *name)
{
    for (unsigned i = c->local_count; i > 0; --i) {
        if (!strcmp(c->locals[i - 1].name, name)) { return (int)i - 1; }
    }
    return -1;
}

static bool add_local(struct compiler *c, const char *name)
{
    int old = lookup_local(c, name);
    if ((old >= 0 && c->locals[old].depth == c->scope) || c->local_count == LOCALS) {
        return fail(c, "duplicate or too many local variables");
    }
    struct local *l = &c->locals[c->local_count++];
    (void)strlcpy(l->name, name, sizeof(l->name));
    l->depth = c->scope;
    l->type = (struct type){0};
    return true;
}

static int fn_index(struct compiler *c, const char *name)
{
    for (unsigned i = 0; i < c->function_count; ++i) {
        if (!strcmp(c->functions[i].name, name)) { return (int)i; }
    }
    if (c->function_count == FUNCTIONS) {
        fail(c, "too many functions");
        return -1;
    }
    (void)strlcpy(c->functions[c->function_count].name, name, sizeof(c->functions[c->function_count].name));
    return (int)c->function_count++;
}

static bool call_fn(struct compiler *c, const char *name, unsigned argc)
{
    int fn = fn_index(c, name);
    if (fn < 0 || c->call_count == CALLS) { return fail(c, "too many function calls"); }
    c->calls[c->call_count++] = (struct call){here(c), (unsigned)fn, argc, c->token.line, false};
    return emit(c, 0);
}

static bool expression(struct compiler *, unsigned);
static bool statement(struct compiler *);

static bool output_string(struct compiler *c)
{
    if (c->token.kind != STRING) { return fail(c, "puts requires a string literal"); }
    size_t at = c->image.size[NATIVE_RO];
    const char *p = c->token.text + 1, *end = c->token.text + c->token.size - 1;
    while (p < end) {
        unsigned char byte = (unsigned char)*p++;
        if (byte == '\\') {
            byte = (unsigned char)*p++;
            if (byte == 'n') {
                byte = '\n';
            } else if (byte == 't') {
                byte = '\t';
            } else if (byte == 'r') {
                byte = '\r';
            } else if (byte != '"' && byte != '\\') {
                return fail(c, "unsupported string escape");
            }
        }
        if (!native_emit(&c->image, NATIVE_RO, &byte, 1)) { return fail(c, "string section is too large"); }
    }
    unsigned char nl = '\n';
    if (!native_emit(&c->image, NATIVE_RO, &nl, 1)) { return fail(c, "string section is too large"); }
    next(c);
    if (!need(c, ')')) { return false; }
    size_t used = c->image.size[NATIVE_RO];
    while (at < used) {
        size_t bytes = used - at > 512 ? 512 : used - at;
        if (c->relocatable) {
            if (!add_reloc(c, 0, OBJ_ADR, (int64_t)at) || !emit(c, 0x10000000U)) { return false; }
        } else if (!literal(c, 0, true, native_address(&c->image, NATIVE_RO, at))) {
            return false;
        }
        if (!literal(c, 1, true, bytes) || !literal(c, 8, true, UOS_SYS_WRITE) || !emit(c, 0xd4000001U)) {
            return false;
        }
        at += bytes;
    }
    return true;
}

static bool primary(struct compiler *c)
{
    c->known = false;
    if (c->token.kind == INTEGER) {
        uint32_t n = c->token.value;
        next(c);
        return known_literal(c, n);
    }
    if (take(c, '(')) { return expression(c, 1) && need(c, ')'); }
    char name[NAME];
    if (!name_token(c, name)) { return false; }
    int slot = lookup_local(c, name);
    if (!take(c, '(')) { return slot >= 0 ? local_load(c, (unsigned)slot) : fail(c, "unknown local variable"); }
    if (slot >= 0) { return fail(c, "integer variable is not callable"); }
    if (!strcmp(name, "puts")) { return output_string(c); }
    if (!strcmp(name, "putchar")) {
        bool ok = expression(c, 1) && need(c, ')') && push(c) && emit(c, 0x910003e0U) && literal(c, 1, true, 1) &&
            literal(c, 8, true, UOS_SYS_WRITE) && emit(c, 0xd4000001U) && emit(c, 0xf100041fU) && pop(c, 0) &&
            emit(c, 0x53001c00U) && emit(c, 0x5a9f0000U);
        c->known = false;
        return ok;
    }
    unsigned argc = 0;
    if (!take(c, ')')) {
        do {
            if (argc++ == PARAMS || !expression(c, 1) || !push(c)) { return fail(c, "invalid call arguments"); }
        } while (take(c, ','));
        if (!need(c, ')')) { return false; }
    }
    for (unsigned i = argc; i > 0; --i) {
        if (!pop(c, i - 1)) { return false; }
    }
    c->known = false;
    return call_fn(c, name, argc);
}

static bool unary(struct compiler *c)
{
    int op = c->token.kind;
    if (op != '-' && op != '+' && op != '~' && op != '!') { return primary(c); }
    next(c);
    struct mark start = mark(c);
    if (!expression(c, 11)) { return false; }
    if (op == '+') { return true; }
    if (c->known) {
        uint32_t n = c->known_value, value = op == '-' ? 0 - n : op == '~' ? ~n : !n;
        if (c->optimize) {
            rewind_code(c, start);
            return known_literal(c, value);
        }
        c->known_value = value;
    }
    if (op == '-') { return emit(c, 0x4b0003e0U); }
    if (op == '~') { return emit(c, 0x2a2003e0U); }
    return emit(c, 0x7100001fU) && emit(c, 0x1a9f17e0U);
}

static unsigned priority(int kind)
{
    switch (kind) {
        case OR: return 1;
        case AND: return 2;
        case '|': return 3;
        case '^': return 4;
        case '&': return 5;
        case EQ:
        case NE: return 6;
        case '<':
        case '>':
        case LE:
        case GE: return 7;
        case SHL:
        case SHR: return 8;
        case '+':
        case '-': return 9;
        case '*':
        case '/':
        case '%': return 10;
        default: return 0;
    }
}

static bool binary_instruction(struct compiler *c, int op, unsigned dst, unsigned lhs, unsigned rhs)
{
    uint32_t regs = rhs << 16 | lhs << 5 | dst;
    switch (op) {
        case '+': return emit(c, 0x0b000000U | regs);
        case '-': return emit(c, 0x4b000000U | regs);
        case '*': return emit(c, 0x1b007c00U | regs);
        case '/': return emit(c, 0x1ac00c00U | regs);
        case '%':
            return emit(c, 0x1ac00c02U | rhs << 16 | lhs << 5) && emit(c, 0x1b008040U | rhs << 16 | lhs << 10 | dst);
        case '&': return emit(c, 0x0a000000U | regs);
        case '|': return emit(c, 0x2a000000U | regs);
        case '^': return emit(c, 0x4a000000U | regs);
        case SHL: return emit(c, 0x1ac02000U | regs);
        case SHR: return emit(c, 0x1ac02800U | regs);
        default: {
            unsigned inverse = op == EQ ? 1 : op == NE ? 0 : op == '<' ? 10 : op == '>' ? 13 : op == LE ? 12 : 11;
            return emit(c, 0x6b00001fU | rhs << 16 | lhs << 5) && emit(c, 0x1a9f07e0U | inverse << 12 | dst);
        }
    }
}

static bool binary(struct compiler *c, int op, unsigned reg)
{ return reg ? binary_instruction(c, op, 0, reg, 0) : pop(c, 1) && binary_instruction(c, op, 0, 1, 0); }

static uint32_t fold(int op, uint32_t a, uint32_t b)
{
    int64_t x = (int32_t)a, y = (int32_t)b;
    switch (op) {
        case '+': return a + b;
        case '-': return a - b;
        case '*': return a * b;
        case '/': return y ? (uint32_t)(x / y) : 0;
        case '%': return y ? (uint32_t)(x % y) : a;
        case '&': return a & b;
        case '|': return a | b;
        case '^': return a ^ b;
        case SHL: return a << (b & 31);
        case SHR: return (uint32_t)((int32_t)a >> (b & 31));
        case EQ: return a == b;
        case NE: return a != b;
        case '<': return x < y;
        case '>': return x > y;
        case LE: return x <= y;
        default: return x >= y;
    }
}

static int enum_index(const struct compiler *c, const char *name)
{
    for (unsigned i = 0; i < c->enum_count; ++i) {
        if (!strcmp(c->enums[i].name, name)) { return (int)i; }
    }
    return -1;
}

static bool constant(struct compiler *c, unsigned min, unsigned depth, uint32_t *value)
{
    if (depth > MAX_DEPTH) { return fail(c, "constant expression nesting is too deep"); }
    int op = c->token.kind;
    if (op == '+' || op == '-' || op == '~' || op == '!') {
        next(c);
        if (!constant(c, 11, depth + 1, value)) { return false; }
        if (op == '-') {
            *value = 0u - *value;
        } else if (op == '~') {
            *value = ~*value;
        } else if (op == '!') {
            *value = !*value;
        }
    } else if (take(c, '(')) {
        if (!constant(c, 1, depth + 1, value) || !need(c, ')')) { return false; }
    } else if (op == INTEGER) {
        *value = c->token.value;
        next(c);
    } else {
        char name[NAME];
        if (op != WORD || !name_token(c, name)) { return fail(c, "expected a constant expression"); }
        int found = enum_index(c, name);
        if (found < 0) { return fail(c, "unknown enumerator"); }
        *value = c->enums[found].value;
    }
    while (priority(c->token.kind) >= min) {
        op = c->token.kind;
        unsigned rank = priority(op);
        uint32_t rhs;
        next(c);
        if (!constant(c, rank + 1, depth + 1, &rhs)) { return false; }
        if (((op == '/' || op == '%') && !rhs) || ((op == SHL || op == SHR) && rhs >= 32)) {
            return fail(c, "invalid arithmetic in constant expression");
        }
        *value = op == AND ? *value && rhs : op == OR ? *value || rhs : fold(op, *value, rhs);
    }
    return true;
}

/* Single-assignment values for side-effect-free integer expressions. Calls
 * and short-circuit expressions use the control-flow emitter below. */
enum { IR_LIMIT = 128, IR_CONST = 500, IR_LOCAL, IR_NEG, IR_NOT, IR_INV, IR_REGS = 7 };
struct value {
    uint32_t literal;
    uint16_t op, left, right, last;
    uint8_t reg;
    bool live;
};
struct expression_ir {
    struct value values[IR_LIMIT];
    unsigned count;
};

static int ir_add(struct expression_ir *ir, unsigned op, unsigned a, unsigned b, uint32_t literal)
{
    if (ir->count == IR_LIMIT) { return -1; }
    unsigned n = ir->count++;
    ir->values[n] = (struct value){literal, (uint16_t)op, (uint16_t)a, (uint16_t)b, (uint16_t)n, 0, false};
    return (int)n;
}

static int ir_parse(struct compiler *c, struct expression_ir *ir, unsigned min, unsigned depth)
{
    if (depth == MAX_DEPTH || c->error) { return -1; }
    int left, first = c->token.kind;
    if (first == INTEGER) {
        left = ir_add(ir, IR_CONST, 0, 0, c->token.value);
        next(c);
    } else if (take(c, '(')) {
        left = ir_parse(c, ir, 1, depth + 1);
        if (left < 0 || !take(c, ')')) { return -1; }
    } else if (first == '+' || first == '-' || first == '~' || first == '!') {
        next(c);
        left = ir_parse(c, ir, 11, depth + 1);
        if (left < 0) { return -1; }
        if (first != '+') {
            const struct value *v = &ir->values[left];
            unsigned op = first == '-' ? IR_NEG : first == '!' ? IR_NOT : IR_INV;
            uint32_t n = v->literal;
            left = v->op == IR_CONST ? ir_add(
                                           ir, IR_CONST, 0, 0,
                                           first == '-'       ? 0 - n
                                               : first == '!' ? !n
                                                              : ~n)
                                     : ir_add(ir, op, (unsigned)left, (unsigned)left, 0);
        }
    } else {
        char name[NAME];
        if (first != WORD || c->token.size >= sizeof(name)) { return -1; }
        memcpy(name, c->token.text, c->token.size);
        name[c->token.size] = 0;
        int slot = lookup_local(c, name);
        if (slot < 0) { return -1; }
        next(c);
        if (c->token.kind == '(') { return -1; }
        left = ir_add(ir, IR_LOCAL, 0, 0, (unsigned)slot);
    }
    while (left >= 0 && priority(c->token.kind) >= min) {
        int op = c->token.kind;
        if (op == AND || op == OR) { return -1; }
        next(c);
        int right = ir_parse(c, ir, priority(op) + 1, depth + 1);
        if (right < 0) { return -1; }
        const struct value *a = &ir->values[left], *b = &ir->values[right];
        left = a->op == IR_CONST && b->op == IR_CONST ? ir_add(ir, IR_CONST, 0, 0, fold(op, a->literal, b->literal))
                                                      : ir_add(ir, (unsigned)op, (unsigned)left, (unsigned)right, 0);
    }
    return left;
}

static bool ir_registers(struct expression_ir *ir, unsigned root)
{
    ir->values[root].live = true;
    for (unsigned i = root + 1; i > 0;) {
        struct value *v = &ir->values[--i];
        if (!v->live || v->op == IR_CONST || v->op == IR_LOCAL) { continue; }
        struct value *a = &ir->values[v->left], *b = &ir->values[v->right];
        a->live = b->live = true;
        if (a->last < i) { a->last = (uint16_t)i; }
        if (b->last < i) { b->last = (uint16_t)i; }
    }
    unsigned end[IR_REGS] = {0};
    for (unsigned i = 0; i <= root; ++i) {
        struct value *v = &ir->values[i];
        if (!v->live) { continue; }
        unsigned reg = 0;
        while (reg < IR_REGS && end[reg] > i) { ++reg; }
        if (reg == IR_REGS) { return false; }
        v->reg = (uint8_t)(9 + reg);
        end[reg] = v->last;
    }
    return true;
}

/* Failed speculation restores the lexer before the fallback emitter. Values
 * that outlive the register set use the existing stack-spilling backend. */
static __attribute__((noinline)) int ir_expression(struct compiler *c, unsigned min)
{
    struct expression_ir ir;
    ir.count = 0;
    struct token saved = c->token;
    const char *p = c->p, *error = c->error;
    unsigned line = c->line, error_line = c->error_line;
    int root = ir_parse(c, &ir, min, 0);
    if (root < 0 || c->error || !ir_registers(&ir, (unsigned)root)) {
        c->token = saved;
        c->p = p;
        c->line = line;
        c->error = error;
        c->error_line = error_line;
        return 0;
    }
    struct value *last = &ir.values[root];
    if (last->op == IR_CONST) { return known_literal(c, last->literal) ? 1 : -1; }
    c->known = false;
    for (int i = 0; i <= root; ++i) {
        const struct value *v = &ir.values[i];
        if (!v->live) { continue; }
        unsigned target = i == root ? 0 : v->reg;
        if (v->op == IR_CONST) {
            if (!literal(c, target, false, v->literal)) { return -1; }
        } else if (v->op == IR_LOCAL) {
            if (v->literal < LOCAL_REGS) {
                if (!mov_reg(c, target, 19 + v->literal)) { return -1; }
            } else if (!emit(c, 0xb94003a0U | v->literal << 10 | target)) {
                return -1;
            }
        } else {
            const struct value *a = &ir.values[v->left], *b = &ir.values[v->right];
            bool ok;
            if (v->op == IR_NEG) {
                ok = emit(c, 0x4b0003e0U | b->reg << 16 | target);
            } else if (v->op == IR_INV) {
                ok = emit(c, 0x2a2003e0U | b->reg << 16 | target);
            } else if (v->op == IR_NOT) {
                ok = emit(c, 0x7100001fU | b->reg << 5) && emit(c, 0x1a9f17e0U | target);
            } else {
                ok = binary_instruction(c, v->op, target, a->reg, b->reg);
            }
            if (!ok) { return -1; }
        }
    }
    return 1;
}

static bool expression_body(struct compiler *c, unsigned min)
{
    struct mark start = mark(c);
    if (!unary(c)) { return false; }
    unsigned prec;
    while ((prec = priority(c->token.kind)) >= min && !c->error) {
        int op = c->token.kind;
        bool left_known = c->known;
        uint32_t left = c->known_value;
        next(c);
        if (op == AND || op == OR) {
            if (c->optimize && left_known && ((op == OR) == (left != 0))) {
                if (!expression(c, prec + 1)) { return false; }
                rewind_code(c, start);
                if (!known_literal(c, op == OR)) { return false; }
                continue;
            }
            if (!emit(c, 0x7100001fU) || !emit(c, 0x1a9f07e0U)) { return false; }
            size_t test = here(c);
            if (!emit(c, 0) || !expression(c, prec + 1) || !emit(c, 0x7100001fU) || !emit(c, 0x1a9f07e0U) ||
                !condition(c, test, here(c), op == OR)) {
                return false;
            }
            c->known = c->known && left_known;
            if (c->known) { c->known_value = op == OR ? left || c->known_value : left && c->known_value; }
        } else {
            unsigned reg = c->optimize && c->live_temps < TEMP_REGS ? 19 + LOCAL_REGS + c->live_temps : 0;
            if (!(reg ? mov_reg(c, reg, 0) : push(c))) { return false; }
            ++c->live_temps;
            bool ok = expression(c, prec + 1);
            --c->live_temps;
            if (!ok) { return false; }
            c->known = c->known && left_known;
            if (c->known) {
                c->known_value = fold(op, left, c->known_value);
                if (c->optimize) {
                    rewind_code(c, start);
                    if (!known_literal(c, c->known_value)) { return false; }
                    continue;
                }
            }
            if (!binary(c, op, reg)) { return false; }
        }
    }
    return !c->error;
}

static bool expression(struct compiler *c, unsigned min)
{
    if (c->depth == MAX_DEPTH) { return fail(c, "expression or statement nesting is too deep"); }
    ++c->depth;
    int optimized = c->optimize ? ir_expression(c, min) : 0;
    bool ok = optimized ? optimized > 0 : expression_body(c, min);
    --c->depth;
    return ok;
}

static bool type_equal(struct type a, struct type b)
{ return a.base == b.base && a.pointer == b.pointer && a.array == b.array && a.callable == b.callable; }

static unsigned intern_callable(struct compiler *c, struct type result, const struct type *parameters, unsigned count)
{
    for (unsigned i = 0; i < c->callable_count; ++i) {
        const struct callable *sig = &c->callables[i];
        if (sig->count != count || !type_equal(sig->result, result)) { continue; }
        unsigned j = 0;
        while (j < count && type_equal(sig->parameters[j], parameters[j])) { ++j; }
        if (j == count) { return i + 1; }
    }
    if (c->callable_count == CALLABLES) {
        fail(c, "too many function pointer types");
        return 0;
    }
    struct callable *sig = &c->callables[c->callable_count++];
    sig->count = count;
    sig->result = result;
    memcpy(sig->parameters, parameters, count * sizeof(*parameters));
    return c->callable_count;
}

static bool integer_type(struct type t)
{ return !t.pointer && !t.array && (t.base == TYPE_INT || t.base == TYPE_CHAR || t.base == TYPE_LONG); }

static bool scalar_type(struct type t) { return (t.pointer && !t.array) || integer_type(t); }

static unsigned type_alignment(const struct compiler *c, struct type t)
{
    if (t.pointer || t.base == TYPE_LONG) { return 8; }
    if (t.base == TYPE_INT) { return 4; }
    if (t.base == TYPE_CHAR) { return 1; }
    return t.base >= TYPE_STRUCT ? c->records[t.base - TYPE_STRUCT].alignment : 0;
}

static unsigned type_size(const struct compiler *c, struct type t)
{
    unsigned item = t.pointer || t.base < TYPE_STRUCT ? type_alignment(c, t) : c->records[t.base - TYPE_STRUCT].size;
    return item * (t.array ? t.array : 1u);
}

static bool type_start(const struct compiler *c)
{
    return keyword(c, "int") || keyword(c, "char") || keyword(c, "long") || keyword(c, "void") ||
        keyword(c, "struct") || keyword(c, "union") || keyword(c, "enum");
}

static bool enum_type(struct compiler *c)
{
    char tag[NAME] = {0};
    next(c);
    if (c->token.kind == WORD && !name_token(c, tag)) { return false; }
    unsigned prior = 0;
    while (*tag && prior < c->enum_tag_count && strcmp(c->enum_tags[prior], tag)) { ++prior; }
    if (!take(c, '{')) { return (*tag && prior < c->enum_tag_count) || fail(c, "unknown enum tag"); }
    if (*tag && (prior < c->enum_tag_count || c->enum_tag_count == ENUM_TAGS)) {
        return fail(c, "duplicate or too many enum tags");
    }
    uint32_t value = 0;
    for (;;) {
        char name[NAME];
        if (!name_token(c, name) || enum_index(c, name) >= 0 || c->enum_count == ENUM_VALUES) {
            return fail(c, "duplicate or too many enumerators");
        }
        if (take(c, '=') && !constant(c, 1, 0, &value)) { return false; }
        (void)strlcpy(c->enums[c->enum_count].name, name, sizeof(c->enums[c->enum_count].name));
        c->enums[c->enum_count++].value = value++;
        if (take(c, '}')) { break; }
        if (!need(c, ',')) { return false; }
        if (take(c, '}')) { break; }
    }
    if (*tag) { (void)strlcpy(c->enum_tags[c->enum_tag_count++], tag, sizeof(c->enum_tags[0])); }
    return true;
}

static bool base_type(struct compiler *c, struct type *t)
{
    *t = (struct type){0};
    if (keyword(c, "enum")) { return enum_type(c); }
    bool union_type = keyword(c, "union");
    if (union_type || keyword(c, "struct")) {
        char name[NAME];
        next(c);
        if (!name_token(c, name)) { return false; }
        unsigned n = 0;
        while (n < c->record_count && strcmp(c->records[n].name, name)) { ++n; }
        if (n == c->record_count) {
            if (n == STRUCTS) { return fail(c, "too many record tags"); }
            (void)strlcpy(c->records[n].name, name, sizeof(c->records[n].name));
            c->records[n].union_type = union_type;
            ++c->record_count;
        } else if (c->records[n].union_type != union_type) {
            return fail(c, "mismatched record tag");
        }
        t->base = (unsigned short)(TYPE_STRUCT + n);
        return true;
    }
    if (!type_start(c)) { return fail(c, "expected a type"); }
    t->base = keyword(c, "char") ? TYPE_CHAR
        : keyword(c, "void")     ? TYPE_VOID
        : keyword(c, "long")     ? TYPE_LONG
                                 : TYPE_INT;
    next(c);
    return true;
}

static bool declarator(struct compiler *c, struct type *t, char name[NAME], bool optional)
{
    while (take(c, '*')) {
        if (++t->pointer > 8) { return fail(c, "pointer nesting is too deep"); }
    }
    if (take(c, '(')) {
        if (++c->depth > MAX_DEPTH) { return fail(c, "function pointer nesting is too deep"); }
        if (!need(c, '*')) { return false; }
        if (optional && c->token.kind == ')') {
            name[0] = 0;
        } else if (!name_token(c, name)) {
            return false;
        }
        if (!need(c, ')') || !need(c, '(')) { return false; }
        struct type parameters[PARAMS];
        unsigned count = 0;
        if (!take(c, ')')) {
            do {
                char unused[NAME];
                if (count == PARAMS || !base_type(c, &parameters[count])) {
                    return fail(c, "invalid callback parameter");
                }
                if (!count && parameters[0].base == TYPE_VOID && c->token.kind == ')') { break; }
                if (!declarator(c, &parameters[count], unused, true) || !scalar_type(parameters[count])) {
                    return fail(c, "callback parameter must be scalar");
                }
                ++count;
            } while (take(c, ','));
            if (!need(c, ')')) { return false; }
        }
        if (!scalar_type(*t) && t->base != TYPE_VOID) { return fail(c, "callback result must be scalar or void"); }
        unsigned id = intern_callable(c, *t, parameters, count);
        if (!id) { return false; }
        *t = (struct type){.base = TYPE_VOID, .pointer = 1, .callable = (unsigned char)id};
        --c->depth;
        return true;
    }
    if (optional && (c->token.kind == ')' || c->token.kind == ',')) {
        name[0] = 0;
    } else if (!name_token(c, name)) {
        return false;
    }
    if (take(c, '[')) {
        uint32_t value;
        if (!constant(c, 1, 0, &value) || !value || value > 4096) { return fail(c, "invalid array bound"); }
        t->array = (unsigned short)value;
        return need(c, ']');
    }
    return true;
}

static bool record_definition(struct compiler *c, struct type type)
{
    struct record *r = &c->records[type.base - TYPE_STRUCT];
    if (r->size) { return fail(c, "duplicate struct definition"); }
    unsigned used = 0, alignment = 1;
    while (!take(c, '}')) {
        if (r->count == FIELDS) { return fail(c, "too many struct members"); }
        struct member *m = &r->member[r->count];
        if (!base_type(c, &m->type) || !declarator(c, &m->type, m->name, false) || !need(c, ';')) { return false; }
        for (unsigned i = 0; i < r->count; ++i) {
            if (!strcmp(r->member[i].name, m->name)) { return fail(c, "duplicate member"); }
        }
        unsigned size = type_size(c, m->type), align = type_alignment(c, m->type);
        unsigned offset = r->union_type ? 0 : (used + align - 1) & ~(align - 1);
        if (!size || offset > TYPED_FRAME || size > TYPED_FRAME - offset) {
            return fail(c, "invalid or too large record member");
        }
        m->offset = offset;
        if (offset + size > used) { used = offset + size; }
        if (align > alignment) { alignment = align; }
        ++r->count;
    }
    if (!used) { return fail(c, "empty struct"); }
    r->size = (used + alignment - 1) & ~(alignment - 1);
    r->alignment = alignment;
    return need(c, ';');
}

static bool typed_local(struct compiler *c, const char *name, struct type type)
{
    unsigned bytes = type_size(c, type), align = type_alignment(c, type);
    if (!bytes) { return fail(c, "incomplete local type"); }
    unsigned offset = (c->frame_used + align - 1) & ~(align - 1);
    if (offset >= TYPED_FRAME || bytes > TYPED_FRAME - offset) { return fail(c, "local stack storage exceeds 32 KiB"); }
    if (!add_local(c, name)) { return false; }
    c->frame_used = offset + bytes;
    if (c->frame_used > c->frame_peak) { c->frame_peak = c->frame_used; }
    c->locals[c->local_count - 1].type = type;
    c->locals[c->local_count - 1].offset = offset;
    return true;
}

static bool push_wide(struct compiler *c) { return emit(c, 0xf81f0fe0U); }
static bool pop_wide(struct compiler *c, unsigned reg) { return emit(c, 0xf84107e0U | reg); }
static bool frame_address(struct compiler *c, unsigned reg, unsigned offset)
{
    if (!emit(c, 0x910003a0U | (offset & 4095) << 10 | reg)) { return false; }
    return offset < 4096 || emit(c, 0x91400000U | (offset >> 12) << 10 | reg << 5 | reg);
}

static bool memory_access(struct compiler *c, struct type type, unsigned address, unsigned value, bool load)
{
    unsigned size = type_size(c, type);
    uint32_t op = size == 8 ? 0xf9000000U : size == 4 ? 0xb9000000U : 0x39000000U;
    return emit(c, op | (load ? 0x00400000U : 0) | address << 5 | value);
}

static bool rvalue(struct compiler *c)
{
    if (!c->lvalue) { return true; }
    c->lvalue = false;
    c->known = false;
    if (c->type.array) {
        c->type.array = 0;
        ++c->type.pointer;
        return true;
    }
    if (!scalar_type(c->type)) { return fail(c, "aggregate value is unsupported; use its address"); }
    return memory_access(c, c->type, 0, 0, true);
}

static bool wide_type(struct type t) { return t.pointer || t.base == TYPE_LONG; }

static bool convert(struct compiler *c, struct type to)
{
    if (type_equal(to, c->type)) { return true; }
    if (to.pointer && !to.callable && !c->type.callable &&
        (c->type.pointer && (to.base == TYPE_VOID || c->type.base == TYPE_VOID) && to.pointer == c->type.pointer)) {
        return true;
    }
    if (to.pointer && integer_type(c->type) && c->known && !c->known_value) { return true; }
    if (!integer_type(to) || !integer_type(c->type)) { return fail(c, "incompatible scalar types"); }
    if (to.base == TYPE_LONG && c->type.base == TYPE_INT) { return emit(c, 0x93407c00U); }
    if (to.base == TYPE_CHAR) { return emit(c, 0x53001c00U); }
    if (to.base == TYPE_INT && c->type.base == TYPE_LONG) { return emit(c, 0x2a0003e0U); }
    return true;
}

static bool typed_expression(struct compiler *, unsigned);

static bool typed_arguments(struct compiler *c, const struct type *params, unsigned expected, unsigned *count)
{
    *count = 0;
    if (!take(c, ')')) {
        do {
            if (*count == PARAMS || !typed_expression(c, 1) || !rvalue(c) || !scalar_type(c->type) ||
                (params && (*count >= expected || !convert(c, params[*count]))) || !push_wide(c)) {
                return fail(c, "invalid call arguments");
            }
            ++*count;
        } while (take(c, ','));
        if (!need(c, ')')) { return false; }
    }
    if (params && *count != expected) { return fail(c, "wrong argument count"); }
    for (unsigned i = *count; i > 0; --i) {
        if (!pop_wide(c, i - 1)) { return false; }
    }
    return true;
}

static bool string_value(struct compiler *c)
{
    size_t offset = c->image.size[NATIVE_RO];
    const char *p = c->token.text + 1, *end = c->token.text + c->token.size - 1;
    while (p < end) {
        unsigned char ch = (unsigned char)*p++;
        if (ch == '\\') {
            ch = (unsigned char)*p++;
            if (ch == 'n') {
                ch = '\n';
            } else if (ch == 'r') {
                ch = '\r';
            } else if (ch == 't') {
                ch = '\t';
            } else if (ch == '0') {
                ch = 0;
            } else if (ch != '\\' && ch != '"' && ch != '\'') {
                return fail(c, "unsupported escape");
            }
        }
        if (!native_emit(&c->image, NATIVE_RO, &ch, 1)) { return fail(c, "string section is too large"); }
    }
    if (!native_emit(&c->image, NATIVE_RO, "", 1)) { return fail(c, "string section is too large"); }
    next(c);
    c->type = (struct type){.base = TYPE_CHAR, .pointer = 1};
    return c->relocatable ? add_reloc(c, 0, OBJ_ADR, (int64_t)offset) && emit(c, 0x10000000U)
                          : literal(c, 0, true, native_address(&c->image, NATIVE_RO, offset));
}

static bool typed_call(struct compiler *c, const char *name)
{
    int id = fn_index(c, name);
    if (id < 0) { return false; }
    const struct function *f = &c->functions[id];
    if (!f->signature && !strcmp(name, "puts") && c->token.kind == STRING) {
        bool ok = output_string(c);
        c->type = (struct type){0};
        return ok;
    }
    if (!f->signature && !strcmp(name, "putchar")) {
        bool ok = typed_expression(c, 1) && rvalue(c) && integer_type(c->type) && need(c, ')') && push(c) &&
            emit(c, 0x910003e0U) && literal(c, 1, true, 1) && literal(c, 8, true, UOS_SYS_WRITE) &&
            emit(c, 0xd4000001U) && emit(c, 0xf100041fU) && pop(c, 0) && emit(c, 0x53001c00U) && emit(c, 0x5a9f0000U);
        c->type = (struct type){0};
        c->lvalue = c->known = false;
        return ok;
    }
    unsigned count;
    if (!typed_arguments(c, f->signature ? f->parameter : NULL, f->argc, &count)) { return false; }
    c->type = f->result;
    c->known = c->lvalue = false;
    return call_fn(c, name, count);
}

static bool typed_primary(struct compiler *c)
{
    c->known = c->lvalue = false;
    c->type = (struct type){0};
    if (c->token.kind == INTEGER) {
        unsigned n = c->token.value;
        next(c);
        return known_literal(c, n);
    }
    if (c->token.kind == STRING) { return string_value(c); }
    if (take(c, '(')) { return typed_expression(c, 1) && need(c, ')'); }
    char name[NAME];
    if (!name_token(c, name)) { return false; }
    int slot = lookup_local(c, name);
    if (slot >= 0) {
        c->type = c->locals[slot].type;
        c->lvalue = true;
        return frame_address(c, 0, c->locals[slot].offset);
    }
    int value = enum_index(c, name);
    if (value >= 0 && c->token.kind != '(') { return known_literal(c, c->enums[value].value); }
    if (take(c, '(')) { return typed_call(c, name); }
    for (unsigned i = 0; i < c->function_count; ++i) {
        const struct function *fn = &c->functions[i];
        if (!fn->signature || strcmp(fn->name, name)) { continue; }
        unsigned id = intern_callable(c, fn->result, fn->parameter, fn->argc);
        if (!id || c->call_count == CALLS) { return fail(c, "too many function references"); }
        c->calls[c->call_count++] = (struct call){here(c), i, fn->argc, c->token.line, true};
        c->type = (struct type){.base = TYPE_VOID, .pointer = 1, .callable = (unsigned char)id};
        return emit(c, 0x10000000U);
    }
    return fail(c, "unknown local variable");
}

static bool element_offset(struct compiler *c, unsigned reg, struct type item, struct type index)
{
    unsigned size = type_size(c, item);
    if (!size || !integer_type(index)) {
        return fail(c, "pointer arithmetic needs a complete element type and an integer");
    }
    if (!wide_type(index) && !emit(c, 0x93407c00U | reg << 5 | reg)) { return false; }
    return size == 1 || (literal(c, 2, true, size) && emit(c, 0x9b007c00U | 2u << 16 | reg << 5 | reg));
}

static bool typed_postfix(struct compiler *c)
{
    if (!typed_primary(c)) { return false; }
    for (;;) {
        if (take(c, '(')) {
            if (c->type.pointer != 1 || !c->type.callable || !rvalue(c) || !push_wide(c)) {
                return fail(c, "call requires a function pointer");
            }
            const struct callable *sig = &c->callables[c->type.callable - 1];
            unsigned count;
            if (!typed_arguments(c, sig->parameters, sig->count, &count) || !pop_wide(c, 9) || !emit(c, 0xd63f0120u)) {
                return false;
            }
            c->type = sig->result;
            c->known = c->lvalue = false;
        } else if (take(c, '[')) {
            if (!rvalue(c) || !c->type.pointer) { return fail(c, "index needs a pointer"); }
            struct type item = c->type;
            --item.pointer;
            if (!push_wide(c) || !typed_expression(c, 1) || !rvalue(c) || !need(c, ']') ||
                !element_offset(c, 0, item, c->type) || !pop_wide(c, 1) || !emit(c, 0x8b000020U)) {
                return false;
            }
            c->type = item;
            c->lvalue = true;
            c->known = false;
        } else if (c->token.kind == '.' || c->token.kind == ARROW) {
            bool indirect = c->token.kind == ARROW;
            next(c);
            if (indirect) {
                if (!rvalue(c) || !c->type.pointer) { return fail(c, "arrow needs a struct pointer"); }
                --c->type.pointer;
                c->lvalue = true;
            }
            if (!c->lvalue || c->type.pointer || c->type.array || c->type.base < TYPE_STRUCT) {
                return fail(c, "member access needs a struct");
            }
            char name[NAME];
            if (!name_token(c, name)) { return false; }
            const struct record *r = &c->records[c->type.base - TYPE_STRUCT];
            unsigned i = 0;
            while (i < r->count && strcmp(r->member[i].name, name)) { ++i; }
            if (i == r->count) { return fail(c, "unknown member"); }
            c->type = r->member[i].type;
            c->known = false;
            if (r->member[i].offset && !emit(c, 0x91000000U | r->member[i].offset << 10)) { return false; }
        } else {
            return true;
        }
    }
}

static bool typed_unary(struct compiler *c)
{
    int op = c->token.kind;
    if (op != '&' && op != '*' && op != '!' && op != '-' && op != '+' && op != '~') { return typed_postfix(c); }
    next(c);
    if (!typed_expression(c, 11)) { return false; }
    if (op == '&') {
        if (!c->lvalue || c->type.array || c->type.pointer == 8) {
            return fail(c, "address needs an addressable object");
        }
        ++c->type.pointer;
        c->lvalue = false;
        c->known = false;
        return true;
    }
    if (!rvalue(c)) { return false; }
    if (op == '*') {
        if (!c->type.pointer || (!--c->type.pointer && c->type.base == TYPE_VOID)) {
            return fail(c, "invalid dereference");
        }
        c->lvalue = true;
        c->known = false;
        return true;
    }
    bool wide = wide_type(c->type);
    uint32_t flag = wide ? 0x80000000U : 0;
    if (op == '!') {
        c->type = (struct type){0};
        c->known = false;
        return emit(c, 0x7100001fU | flag) && emit(c, 0x1a9f17e0U);
    }
    if (!integer_type(c->type)) { return fail(c, "unary operator requires an integer"); }
    if (c->type.base == TYPE_CHAR) { c->type.base = TYPE_INT; }
    if (op == '+') { return true; }
    c->known = false;
    return emit(c, (op == '-' ? 0x4b0003e0U : 0x2a2003e0U) | flag);
}

static bool typed_binary(struct compiler *c, int op, struct type left, bool left_zero)
{
    struct type right = c->type;
    bool right_zero = c->known && !c->known_value;
    bool compare = op == EQ || op == NE || op == '<' || op == '>' || op == LE || op == GE;
    if (left.pointer || right.pointer) {
        if (compare) {
            if (!(left.pointer && right.pointer &&
                  (type_equal(left, right) || left.base == TYPE_VOID || right.base == TYPE_VOID)) &&
                !(left.pointer && right_zero) && !(right.pointer && left_zero)) {
                return fail(c, "incompatible pointer comparison");
            }
            unsigned inverse = op == EQ ? 1 : op == NE ? 0 : op == '<' ? 2 : op == '>' ? 9 : op == LE ? 8 : 3;
            c->type = (struct type){0};
            return emit(c, 0xeb00003fU) && emit(c, 0x1a9f07e0U | inverse << 12);
        }
        if (left.pointer && right.pointer) {
            if (op != '-' || !type_equal(left, right)) { return fail(c, "invalid pointer subtraction"); }
            --left.pointer;
            unsigned size = type_size(c, left);
            c->type = (struct type){.base = TYPE_LONG};
            return size && emit(c, 0xcb000020U) && (size == 1 || (literal(c, 2, true, size) && emit(c, 0x9ac20c00U)));
        }
        if (left.pointer) {
            c->type = left;
            --left.pointer;
            return (op == '+' || op == '-') && element_offset(c, 0, left, right) &&
                emit(c, op == '+' ? 0x8b000020U : 0xcb000020U);
        }
        c->type = right;
        --right.pointer;
        return op == '+' && element_offset(c, 1, right, left) && emit(c, 0x8b010000U);
    }
    if (!integer_type(left) || !integer_type(right)) { return fail(c, "binary operator requires scalar operands"); }
    bool wide = wide_type(left) || wide_type(right);
    c->type = (struct type){.base = wide && !compare ? TYPE_LONG : TYPE_INT};
    if (!wide) { return binary_instruction(c, op, 0, 1, 0); }
    if ((!wide_type(left) && !emit(c, 0x93407c21U)) || (!wide_type(right) && !emit(c, 0x93407c00U))) { return false; }
    if (compare) {
        unsigned inverse = op == EQ ? 1 : op == NE ? 0 : op == '<' ? 10 : op == '>' ? 13 : op == LE ? 12 : 11;
        return emit(c, 0xeb00003fU) && emit(c, 0x1a9f07e0U | inverse << 12);
    }
    switch (op) {
        case '+': return emit(c, 0x8b000020U);
        case '-': return emit(c, 0xcb000020U);
        case '*': return emit(c, 0x9b007c20U);
        case '/': return emit(c, 0x9ac00c20U);
        case '%': return emit(c, 0x9ac00c22U) && emit(c, 0x9b008440U);
        case '&': return emit(c, 0x8a000020U);
        case '|': return emit(c, 0xaa000020U);
        case '^': return emit(c, 0xca000020U);
        case SHL: return emit(c, 0x9ac02020U);
        case SHR: return emit(c, 0x9ac02820U);
        default: return fail(c, "invalid operator");
    }
}

static bool truth(struct compiler *c)
{
    if (!rvalue(c) || !scalar_type(c->type)) { return fail(c, "condition requires a scalar"); }
    return emit(c, wide_type(c->type) ? 0xf100001fU : 0x7100001fU) && emit(c, 0x1a9f07e0U);
}

static bool typed_expression_body(struct compiler *c, unsigned min)
{
    if (!typed_unary(c)) { return false; }
    unsigned prec;
    while ((prec = priority(c->token.kind)) >= min) {
        int op = c->token.kind;
        next(c);
        if (op == AND || op == OR) {
            if (!truth(c)) { return false; }
            size_t test = here(c);
            if (!emit(c, 0) || !typed_expression(c, prec + 1) || !truth(c) || !condition(c, test, here(c), op == OR)) {
                return false;
            }
            c->type = (struct type){0};
        } else {
            if (!rvalue(c)) { return false; }
            struct type left = c->type;
            bool zero = c->known && !c->known_value;
            if (!push_wide(c) || !typed_expression(c, prec + 1) || !rvalue(c) || !pop_wide(c, 1) ||
                !typed_binary(c, op, left, zero)) {
                return fail(c, "invalid binary expression");
            }
        }
        c->lvalue = c->known = false;
    }
    if (min == 1 && take(c, '=')) {
        struct type left = c->type;
        if (!c->lvalue || !scalar_type(left) || !push_wide(c) || !typed_expression(c, 1) || !rvalue(c) ||
            !convert(c, left) || !pop_wide(c, 1) || !memory_access(c, left, 1, 0, false)) {
            return fail(c, "invalid assignment");
        }
        c->type = left;
        c->lvalue = c->known = false;
    }
    return true;
}

static bool typed_expression(struct compiler *c, unsigned min)
{
    if (c->depth >= MAX_DEPTH) { return fail(c, "expression nesting is too deep"); }
    ++c->depth;
    bool ok = typed_expression_body(c, min);
    --c->depth;
    return ok;
}

static bool restore_return(struct compiler *c)
{
    if (c->extended) {
        size_t at = here(c);
        if (!emit(c, c->return_head)) { return false; }
        c->return_head = (uint32_t)at;
        return true;
    }
    if (c->optimize) {
        for (unsigned i = 0; i < SAVED_REGS; ++i) {
            if (!emit(c, 0xf94003a0u | ((LOCALS * 4 / 8 + i) << 10) | (19 + i))) { return false; }
        }
    }
    return emit(c, 0x910003ffU | ((LOCALS * 4U + (c->optimize ? SAVED_REGS * 8U : 0)) << 10)) && emit(c, 0xa8c17bfdU) &&
        emit(c, 0xd65f03c0U);
}

static bool block(struct compiler *c)
{
    unsigned base = c->local_count, used = c->frame_used;
    bool terminated = false;
    ++c->scope;
    while (c->token.kind != '}') {
        struct mark before = mark(c);
        if (!c->token.kind || !statement(c)) { return fail(c, "invalid or unterminated block"); }
        if (terminated && c->optimize && !c->breaks) { rewind_code(c, before); }
        terminated |= c->returns;
    }
    next(c);
    c->local_count = base;
    c->frame_used = used;
    --c->scope;
    c->returns = terminated;
    return true;
}

static bool declaration(struct compiler *c)
{
    next(c);
    char name[NAME];
    if (!name_token(c, name)) { return false; }
    if (take(c, '=')) {
        if (!expression(c, 1)) { return false; }
    } else if (!literal(c, 0, false, 0)) {
        return false;
    }
    return need(c, ';') && add_local(c, name) && local_store(c, c->local_count - 1, 0);
}

static bool zero_local(struct compiler *c, unsigned offset, unsigned bytes);

static bool initialize(struct compiler *c, struct type type, unsigned offset, unsigned depth)
{
    if (depth > MAX_DEPTH) { return fail(c, "initializer nesting is too deep"); }
    if (scalar_type(type)) {
        bool braces = take(c, '{');
        if (!typed_expression(c, 1) || !rvalue(c) || !convert(c, type)) { return false; }
        if (braces) {
            (void)take(c, ',');
            if (!need(c, '}')) { return false; }
        }
        return frame_address(c, 1, offset) && memory_access(c, type, 1, 0, false);
    }
    if (!need(c, '{') || !zero_local(c, offset, type_size(c, type))) { return false; }
    const struct record *record = type.array ? NULL : &c->records[type.base - TYPE_STRUCT];
    unsigned entries = type.array ? type.array : record->count;
    type.array = 0;
    unsigned i = 0;
    bool union_initialized = false;
    while (!take(c, '}')) {
        if (take(c, '.')) {
            char name[NAME];
            if (!record) { return fail(c, "member designator needs a record"); }
            if (!name_token(c, name)) { return false; }
            i = 0;
            while (i < record->count && strcmp(record->member[i].name, name)) { ++i; }
            if (i == record->count) { return fail(c, "unknown initializer member"); }
            if (!need(c, '=')) { return false; }
        } else if (take(c, '[')) {
            uint32_t index;
            if (record) { return fail(c, "index designator needs an array"); }
            if (!constant(c, 1, 0, &index) || !need(c, ']') || !need(c, '=')) { return false; }
            if (index >= entries) { return fail(c, "initializer index out of range"); }
            i = (unsigned)index;
        }
        if (i >= entries) { return fail(c, "too many initializers"); }
        if (record && record->union_type && union_initialized && !zero_local(c, offset, record->size)) { return false; }
        struct type member = record ? record->member[i].type : type;
        unsigned at = record ? record->member[i].offset : i * type_size(c, type);
        if (!initialize(c, member, offset + at, depth + 1)) { return false; }
        if (record && record->union_type) {
            union_initialized = true;
            i = entries;
        } else {
            ++i;
        }
        if (c->token.kind != '}' && !need(c, ',')) { return false; }
    }
    return true;
}

static bool zero_local(struct compiler *c, unsigned offset, unsigned bytes)
{
    if (!frame_address(c, 1, offset) || !literal(c, 2, false, bytes)) { return false; }
    size_t loop = here(c);
    /* strb wzr,[x1],#1; subs w2,w2,#1; b.ne loop */
    if (!emit(c, 0x3800143fU) || !emit(c, 0x71000442U)) { return false; }
    size_t back = here(c);
    return emit(c, 0) && branch(c, back, loop, 0x54000001U, 19, 5);
}

static bool typed_declaration(struct compiler *c)
{
    struct type type;
    char name[NAME];
    bool enumeration = keyword(c, "enum");
    if (!base_type(c, &type)) { return false; }
    if (enumeration && take(c, ';')) { return true; }
    if (!declarator(c, &type, name, false) || !typed_local(c, name, type)) { return false; }
    unsigned offset = c->locals[c->local_count - 1].offset;
    if (scalar_type(type)) {
        if (take(c, '=')) { return initialize(c, type, offset, 0) && need(c, ';'); }
        return literal(c, 0, true, 0) && need(c, ';') && frame_address(c, 1, offset) &&
            memory_access(c, type, 1, 0, false);
    }
    if (take(c, '=') && !initialize(c, type, offset, 0)) { return false; }
    return need(c, ';');
}

static bool patch_jumps(struct compiler *c, uint32_t head, size_t end)
{
    for (uint32_t at = head; at != UINT32_MAX;) {
        uint32_t next_at = (uint32_t)obj_get(c->image.data[NATIVE_TEXT] + at, 4);
        if (!jump(c, at, end)) { return false; }
        at = next_at;
    }
    return true;
}

static bool close_breaks(struct compiler *c, struct break_scope *scope, size_t end)
{
    c->breaks = scope->outer;
    return patch_jumps(c, scope->head, end);
}

static struct goto_label *goto_label(struct compiler *c)
{
    char name[NAME];
    if (!name_token(c, name)) { return NULL; }
    for (unsigned i = 0; i < c->label_count; ++i) {
        if (!strcmp(c->labels[i].name, name)) { return &c->labels[i]; }
    }
    if (c->label_count == GOTO_LABELS) {
        fail(c, "too many labels in function");
        return NULL;
    }
    struct goto_label *label = &c->labels[c->label_count++];
    *label = (struct goto_label){.head = UINT32_MAX, .offset = SIZE_MAX};
    (void)strlcpy(label->name, name, sizeof(label->name));
    return label;
}

static bool switch_body(struct compiler *c)
{
    enum { CASES = 64 };
    struct {
        uint32_t value;
        size_t offset;
    } labels[CASES];
    unsigned count = 0, locals = c->local_count, used = c->frame_used;
    size_t otherwise = SIZE_MAX;
    next(c);
    if (!need(c, '(') || !typed_expression(c, 1) || !rvalue(c) || !integer_type(c->type) || c->type.base == TYPE_LONG ||
        !need(c, ')') || !need(c, '{')) {
        return fail(c, "switch requires an int expression and a block");
    }
    size_t initial = here(c);
    if (!emit(c, 0)) { return false; }
    struct break_scope scope = {c->breaks, UINT32_MAX};
    c->breaks = &scope;
    ++c->scope;
    bool ok = true;
    while (ok && !take(c, '}')) {
        if (keyword(c, "case")) {
            next(c);
            uint32_t key;
            if (!constant(c, 1, 0, &key) || count == CASES || !need(c, ':')) {
                ok = fail(c, "invalid case constant or too many cases");
                break;
            }
            for (unsigned i = 0; i < count; ++i) {
                if (labels[i].value == key) {
                    ok = fail(c, "duplicate case");
                    break;
                }
            }
            labels[count].value = key;
            labels[count++].offset = here(c);
        } else if (keyword(c, "default")) {
            next(c);
            if (otherwise != SIZE_MAX || !need(c, ':')) {
                ok = fail(c, "invalid default label");
                break;
            }
            otherwise = here(c);
        } else {
            ok = c->token.kind && statement(c);
        }
    }
    c->local_count = locals;
    c->frame_used = used;
    --c->scope;
    c->returns = false;
    if (ok) {
        size_t body_end = here(c);
        ok = emit(c, 0) && jump(c, initial, here(c));
        for (unsigned i = 0; ok && i < count; ++i) {
            ok = literal(c, 1, false, labels[i].value) && emit(c, 0x6b01001fU);
            size_t test = here(c);
            ok = ok && emit(c, 0) && branch(c, test, labels[i].offset, 0x54000000U, 19, 5);
        }
        if (ok && otherwise != SIZE_MAX) {
            size_t at = here(c);
            ok = emit(c, 0) && jump(c, at, otherwise);
        }
        ok = ok && jump(c, body_end, here(c)) && close_breaks(c, &scope, here(c));
    }
    c->breaks = scope.outer;
    return ok;
}

static bool statement_body(struct compiler *c)
{
    if (take(c, '{')) { return block(c); }
    if (take(c, ';')) { return true; }
    if (c->extended && type_start(c)) { return typed_declaration(c); }
    if (keyword(c, "int")) { return declaration(c); }
    if (c->extended && keyword(c, "goto")) {
        next(c);
        struct goto_label *label = goto_label(c);
        if (!label || !need(c, ';')) { return false; }
        size_t at = here(c);
        if (label->offset != SIZE_MAX) { return emit(c, 0) && jump(c, at, label->offset); }
        if (!emit(c, label->head)) { return false; }
        label->head = (uint32_t)at;
        return true;
    }
    if (keyword(c, "switch")) { return switch_body(c); }
    if (keyword(c, "break")) {
        next(c);
        if (!c->breaks || !need(c, ';')) { return fail(c, "break outside a loop or switch"); }
        uint32_t at = (uint32_t)here(c);
        if (!emit(c, c->breaks->head)) { return false; }
        c->breaks->head = at;
        return true;
    }
    if (keyword(c, "return")) {
        next(c);
        c->returns = true;
        if (!c->extended) { return expression(c, 1) && need(c, ';') && restore_return(c); }
        if (c->return_type.base == TYPE_VOID && !c->return_type.pointer) { return need(c, ';') && restore_return(c); }
        return typed_expression(c, 1) && rvalue(c) && convert(c, c->return_type) && need(c, ';') && restore_return(c);
    }
    bool loop = keyword(c, "while");
    if (loop || keyword(c, "if")) {
        next(c);
        size_t start = here(c);
        if (!need(c, '(') || !(c->extended ? typed_expression(c, 1) && truth(c) : expression(c, 1)) || !need(c, ')')) {
            return false;
        }
        size_t test = here(c);
        struct break_scope scope = {c->breaks, UINT32_MAX};
        if (loop) { c->breaks = &scope; }
        bool body = emit(c, 0) && statement(c);
        if (loop) {
            c->breaks = scope.outer;
            size_t back = here(c);
            c->returns = false;
            return body && emit(c, 0) && jump(c, back, start) && condition(c, test, here(c), false) &&
                close_breaks(c, &scope, here(c));
        }
        if (!body) { return false; }
        if (keyword(c, "else")) {
            next(c);
            size_t skip = here(c);
            bool then_returns = c->returns;
            bool ok = emit(c, 0) && condition(c, test, here(c), false) && statement(c) && jump(c, skip, here(c));
            c->returns = then_returns && c->returns;
            return ok;
        }
        c->returns = false;
        return condition(c, test, here(c), false);
    }
    if (c->extended) {
        if (c->token.kind == WORD) {
            struct token saved = c->token;
            const char *resume = c->p;
            unsigned line = c->line;
            next(c);
            bool labeled = c->token.kind == ':';
            c->token = saved;
            c->p = resume;
            c->line = line;
            if (labeled) {
                struct goto_label *label = goto_label(c);
                if (!label || !need(c, ':')) { return false; }
                if (label->offset != SIZE_MAX) { return fail(c, "duplicate label"); }
                label->offset = here(c);
                return patch_jumps(c, label->head, label->offset) && statement(c);
            }
        }
        return typed_expression(c, 1) && need(c, ';');
    }
    if (c->token.kind == WORD) {
        struct token saved = c->token;
        const char *resume = c->p;
        unsigned line = c->line;
        next(c);
        if (take(c, '=')) {
            char name[NAME];
            if (saved.size >= sizeof(name)) { return fail(c, "invalid assignment"); }
            memcpy(name, saved.text, saved.size);
            name[saved.size] = 0;
            int slot = lookup_local(c, name);
            return slot >= 0 ? expression(c, 1) && need(c, ';') && local_store(c, (unsigned)slot, 0)
                             : fail(c, "assignment to unknown local variable");
        }
        c->token = saved;
        c->p = resume;
        c->line = line;
    }
    return expression(c, 1) && need(c, ';');
}

static bool statement(struct compiler *c)
{
    if (c->depth == MAX_DEPTH) { return fail(c, "expression or statement nesting is too deep"); }
    ++c->depth;
    c->returns = false;
    bool ok = statement_body(c);
    --c->depth;
    return ok;
}

static bool function(struct compiler *c)
{
    if (!keyword(c, "int")) { return fail(c, "expected int function definition"); }
    next(c);
    char name[NAME];
    if (!name_token(c, name) || !need(c, '(')) { return false; }
    int index = fn_index(c, name);
    if (index < 0) { return false; }
    struct function *f = &c->functions[index];
    if (f->defined || !strcmp(name, "puts") || !strcmp(name, "putchar")) {
        return fail(c, "duplicate or reserved function");
    }
    c->local_count = 0;
    c->scope = 1;
    if (keyword(c, "void")) {
        next(c);
        if (!need(c, ')')) { return false; }
    } else if (!take(c, ')')) {
        do {
            if (c->local_count == PARAMS || !keyword(c, "int")) {
                return fail(c, "expected up to eight int parameters");
            }
            next(c);
            char parameter[NAME];
            if (!name_token(c, parameter) || !add_local(c, parameter)) { return false; }
        } while (take(c, ','));
        if (!need(c, ')')) { return false; }
    }
    f->argc = c->local_count;
    if (take(c, ';')) { return true; }
    f->defined = true;
    f->at = here(c);
    if (!emit(c, 0xa9bf7bfdU) || !emit(c, 0xd10003ffU | ((LOCALS * 4U + (c->optimize ? SAVED_REGS * 8U : 0)) << 10)) ||
        !emit(c, 0x910003fdU) || !need(c, '{')) {
        return false;
    }
    if (c->optimize) {
        for (unsigned i = 0; i < SAVED_REGS; ++i) {
            if (!emit(c, 0xf90003a0u | ((LOCALS * 4 / 8 + i) << 10) | (19 + i))) { return false; }
        }
    }
    for (unsigned i = 0; i < f->argc; ++i) {
        if (!local_store(c, i, i)) { return false; }
    }
    c->scope = 0;
    return block(c) && ((c->optimize && c->returns) || (literal(c, 0, false, 0) && restore_return(c)));
}

static bool typed_function(struct compiler *c)
{
    struct type result;
    char name[NAME];
    bool enumeration = keyword(c, "enum");
    if (!base_type(c, &result)) { return false; }
    if (enumeration && take(c, ';')) { return true; }
    if (result.base >= TYPE_STRUCT) {
        if (take(c, '{')) { return record_definition(c, result); }
        if (take(c, ';')) { return true; }
    }
    if (!declarator(c, &result, name, false) || result.array || (!scalar_type(result) && result.base != TYPE_VOID) ||
        !need(c, '(')) {
        return fail(c, "expected scalar function declaration");
    }
    int index = fn_index(c, name);
    if (index < 0) { return false; }
    struct function *f = &c->functions[index];
    char names[PARAMS][NAME];
    struct type parameters[PARAMS];
    unsigned count = 0;
    if (!take(c, ')')) {
        do {
            if (count == PARAMS || !base_type(c, &parameters[count])) {
                return fail(c, "expected up to eight parameters");
            }
            if (!count && parameters[0].base == TYPE_VOID && c->token.kind == ')') { break; }
            if (!declarator(c, &parameters[count], names[count], true)) { return false; }
            if (parameters[count].array) {
                parameters[count].array = 0;
                ++parameters[count].pointer;
            }
            if (!scalar_type(parameters[count])) { return fail(c, "parameter must be scalar"); }
            ++count;
        } while (take(c, ','));
        if (!need(c, ')')) { return false; }
    }
    if (f->signature) {
        if (f->argc != count || !type_equal(f->result, result)) { return fail(c, "conflicting function declaration"); }
        for (unsigned i = 0; i < count; ++i) {
            if (!type_equal(parameters[i], f->parameter[i])) { return fail(c, "conflicting parameter type"); }
        }
    }
    f->argc = count;
    f->result = result;
    f->signature = true;
    memcpy(f->parameter, parameters, count * sizeof(*parameters));
    if (take(c, ';')) { return true; }
    if (f->defined || !need(c, '{')) { return fail(c, "duplicate function definition"); }
    f->defined = true;
    f->at = here(c);
    c->local_count = c->frame_used = c->frame_peak = 0;
    c->scope = 1;
    c->return_type = result;
    c->return_head = UINT32_MAX;
    c->label_count = 0;
    if (!emit(c, 0xa9bf7bfdU)) { return false; }
    size_t allocation = here(c);
    if (!emit(c, 0) || !emit(c, 0) || !emit(c, 0x910003fdU)) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        if (!names[i][0] || !typed_local(c, names[i], parameters[i]) || !frame_address(c, 9, c->locals[i].offset) ||
            !memory_access(c, parameters[i], 9, i, false)) {
            return fail(c, "invalid function parameter");
        }
    }
    c->scope = 0;
    if (!block(c) || (!c->returns && !literal(c, 0, false, 0))) { return false; }
    for (unsigned i = 0; i < c->label_count; ++i) {
        if (c->labels[i].offset == SIZE_MAX) { return fail(c, "goto to undefined label"); }
    }
    unsigned frame = (c->frame_peak + 15) & ~15u, high = frame >> 12, low = frame & 4095;
    dev_le(c->image.data[NATIVE_TEXT] + allocation, 0xd14003ffU | high << 10, 4);
    dev_le(c->image.data[NATIVE_TEXT] + allocation + 4, 0xd10003ffU | low << 10, 4);
    struct break_scope returns = {.head = c->return_head};
    return close_breaks(c, &returns, here(c)) && emit(c, 0x910003ffU | low << 10) &&
        emit(c, 0x914003ffU | high << 10) && emit(c, 0xa8c17bfdU) && emit(c, 0xd65f03c0U);
}

static bool typed_source(struct compiler *lex, const char *source)
{
    /* Preserve the integer optimizer on its existing subset. The typed path
     * gives every local a stable address and uses the full AArch64 registers. */
    lex->p = source;
    lex->line = 1;
    lex->error = NULL;
    bool after_int = false, after_parenthesis = false;
    for (next(lex); lex->token.kind && !lex->error; next(lex)) {
        if (keyword(lex, "char") || keyword(lex, "long") || keyword(lex, "struct") || keyword(lex, "union") ||
            keyword(lex, "enum") || keyword(lex, "switch") || keyword(lex, "goto") || lex->token.kind == '[' ||
            lex->token.kind == '.' || lex->token.kind == ARROW || lex->token.kind == '&' ||
            ((after_int || after_parenthesis) && lex->token.kind == '*')) {
            return true;
        }
        after_int = keyword(lex, "int") || keyword(lex, "void");
        after_parenthesis = lex->token.kind == '(';
    }
    return false;
}

static bool compile(struct compiler *c, const char *source)
{
    c->extended = typed_source(c, source);
    c->error = NULL;
    if (c->extended) { c->optimize = false; }
    c->p = source;
    c->line = 1;
    next(c);
    if (c->relocatable) {
        c->object.symbol[c->object.symbols++] = (struct obj_symbol){.name = ".rodata", .section = NATIVE_RO};
    } else if (!call_fn(c, "main", 0) || !literal(c, 8, true, UOS_SYS_EXIT) || !emit(c, 0xd4000001U)) {
        return false;
    }
    while (c->token.kind && !c->error) {
        if (!(c->extended ? typed_function(c) : function(c))) { return false; }
    }
    if (c->relocatable) {
        unsigned index[FUNCTIONS] = {0};
        for (unsigned i = 0; i < c->function_count; ++i) {
            const struct function *f = &c->functions[i];
            bool used = f->defined;
            for (unsigned j = 0; j < c->call_count && !used; ++j) { used = c->calls[j].fn == i; }
            if (!used) { continue; }
            index[i] = c->object.symbols++;
            struct obj_symbol *symbol = &c->object.symbol[index[i]];
            (void)strlcpy(symbol->name, f->name, sizeof(symbol->name));
            symbol->section = f->defined ? NATIVE_TEXT : OBJ_UNDEF;
            symbol->value = f->at;
            symbol->global = true;
        }
        for (unsigned i = 0; i < c->call_count; ++i) {
            const struct call *call = &c->calls[i];
            const struct function *f = &c->functions[call->fn];
            if (f->defined && f->argc != call->argc) { return fail(c, "wrong argument count"); }
            if (c->object.relocs == OBJ_RELOCS) { return fail(c, "too many relocations"); }
            c->object.reloc[c->object.relocs++] = (struct obj_reloc){
                (uint32_t)call->at, (uint16_t)index[call->fn], call->address ? OBJ_ADR : OBJ_CALL, NATIVE_TEXT, 0};
            if (!call->address) { dev_le(c->image.data[NATIVE_TEXT] + call->at, 0x94000000U, 4); }
        }
        return !c->error;
    }
    for (unsigned i = 0; i < c->call_count && !c->error; ++i) {
        const struct call *call = &c->calls[i];
        const struct function *f = &c->functions[call->fn];
        if (!f->defined || f->argc != call->argc) {
            c->token.line = call->line;
            return fail(c, "undefined function or wrong argument count");
        }
        if (call->address) {
            if (!obj_patch(c->image.data[NATIVE_TEXT] + call->at, OBJ_ADR, f->at, 0, call->at)) { return false; }
        } else if (!branch(c, call->at, f->at, 0x94000000U, 26, 0)) {
            return false;
        }
    }
    return !c->error;
}

int app_main(void)
{
    char input[DEV_PATH], output[DEV_PATH], arg[DEV_PATH], map[DEV_PATH] = {0}, includes[DEV_PATH] = {0};
    static struct compiler c;
    c.optimize = true;
    unsigned first = 1;
    for (; first < uos_argc(); ++first) {
        if (uos_arg(first, arg, sizeof(arg)) <= 0) { return 2; }
        if (!strcmp(arg, "-c")) {
            c.relocatable = true;
        } else if (!strcmp(arg, "-O0")) {
            c.optimize = false;
        } else if (!strcmp(arg, "-I")) {
            if (uos_arg(++first, includes, sizeof(includes)) <= 0) { return 2; }
        } else if (!strcmp(arg, "-g")) {
            if (uos_arg(++first, map, sizeof(map)) <= 0 || !dev_data_path(map)) { return 2; }
        } else {
            break;
        }
    }
    if (uos_argc() != first + 3 || uos_arg(first, input, sizeof(input)) <= 0 ||
        uos_arg(first + 1, output, sizeof(output)) <= 0 || strcmp(output, "-o") ||
        uos_arg(first + 2, output, sizeof(output)) <= 0 || !dev_data_path(output) ||
        (*map && (c.relocatable || !strcmp(map, input) || !strcmp(map, output)))) {
        uos_puts("Usage: ucc [-c] [-O0] [-g /data/MAP] [-I DIR] SOURCE -o /data/OUTPUT\n");
        return 2;
    }
    const char *source = ucc_preprocess(input, *includes ? includes : NULL);
    if (!source) {
        uos_puts("ucc: cannot read source\n");
        return 1;
    }
    bool ok = compile(&c, source);
    if (!ok) {
        printf("ucc: line %u: %s\n", c.error_line, c.error ? c.error : "compilation failed");
    } else if (!(c.relocatable ? native_object(&c.image, &c.object, output) : native_elf(&c.image, 0, output))) {
        uos_puts("ucc: cannot publish ELF\n");
        ok = false;
    } else if (*map && !native_debug_map(&c.image, c.lines, map)) {
        uos_puts("ucc: cannot publish line map\n");
        ok = false;
    }
    return ok ? 0 : 1;
}
