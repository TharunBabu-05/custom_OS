/* Bounded integer Forth with a persistent dictionary for one EL0 session. */
#include "text_io.h"
#include "libc.h"

enum { STACK = 128, CALLS = 64, WORDS = 96, CODE = 2048, NAME = 28, SOURCE = 16384, STEPS = 100000 };
enum opcode { LITERAL, PRIMITIVE, CALL, JUMP, BRANCH, RETURN };
enum builtin { DUP, DROP, SWAP, OVER, DEPTH, ADD, SUB, MUL, DIV, MOD, EQ, LT, GT, AND, OR, XOR, DOT, EMIT, CR, ASSERT };
static const char *const primitives[] = {"dup", "drop", "swap", "over", "depth", "+",   "-", "*",    "/",  "mod",
                                         "=",   "<",    ">",    "and",  "or",    "xor", ".", "emit", "cr", "assert"};
struct instruction {
    uint64_t value;
    uint16_t target;
    uint8_t op;
};
struct word {
    char name[NAME];
    unsigned entry;
};
enum mark_kind { CONDITIONAL, ALTERNATIVE, LOOP };
struct mark {
    enum mark_kind kind;
    unsigned at;
};
struct forth {
    uint64_t stack[STACK];
    struct word words[WORDS];
    struct instruction code[CODE];
    struct mark marks[CALLS];
    unsigned depth, words_used, used, marks_used;
    bool definition;
};

static bool push(struct forth *f, uint64_t value)
{
    if (f->depth == STACK) { return false; }
    f->stack[f->depth++] = value;
    return true;
}

static bool output(uint64_t value)
{
    char text[24];
    unsigned at = sizeof(text);
    text[--at] = ' ';
    bool negative = (int64_t)value < 0;
    if (negative) { value = 0 - value; }
    do {
        text[--at] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    if (negative) { text[--at] = '-'; }
    return text_write(text + at, sizeof(text) - at);
}

static bool primitive(struct forth *f, unsigned op)
{
    if (op == DEPTH) { return push(f, f->depth); }
    if (op == CR) { return text_write("\n", 1); }
    if (!f->depth) { return false; }
    uint64_t b = f->stack[f->depth - 1];
    if (op == DUP) { return push(f, b); }
    if (op == DROP || op == DOT || op == EMIT || op == ASSERT) {
        --f->depth;
        if (op == DOT) { return output(b); }
        if (op == EMIT) {
            char c = (char)b;
            return b <= 127 && text_write(&c, 1);
        }
        return op == DROP || b != 0;
    }
    if (f->depth < 2) { return false; }
    uint64_t a = f->stack[f->depth - 2], result = 0;
    if (op == OVER) { return push(f, a); }
    if (op == SWAP) {
        f->stack[f->depth - 2] = b;
        f->stack[f->depth - 1] = a;
        return true;
    }
    switch (op) {
        case ADD: result = a + b; break;
        case SUB: result = a - b; break;
        case MUL: result = a * b; break;
        case DIV:
        case MOD:
            if (!b || (a == (1ULL << 63) && b == UINT64_MAX)) { return false; }
            result = (uint64_t)(op == DIV ? (int64_t)a / (int64_t)b : (int64_t)a % (int64_t)b);
            break;
        case EQ: result = 0 - (uint64_t)(a == b); break;
        case LT: result = 0 - (uint64_t)((int64_t)a < (int64_t)b); break;
        case GT: result = 0 - (uint64_t)((int64_t)a > (int64_t)b); break;
        case AND: result = a & b; break;
        case OR: result = a | b; break;
        case XOR: result = a ^ b; break;
        default: return false;
    }
    --f->depth;
    f->stack[f->depth - 1] = result;
    return true;
}

static bool execute(struct forth *f, unsigned ip)
{
    unsigned back[CALLS], depth = 0;
    for (unsigned step = 0; step < STEPS && ip < f->used; ++step) {
        struct instruction instruction = f->code[ip++];
        switch (instruction.op) {
            case LITERAL:
                if (!push(f, instruction.value)) { return false; }
                break;
            case PRIMITIVE:
                if (!primitive(f, instruction.target)) { return false; }
                break;
            case CALL:
                if (depth == CALLS) { return false; }
                back[depth++] = ip;
                ip = instruction.target;
                break;
            case JUMP: ip = instruction.target; break;
            case BRANCH:
                if (!f->depth) { return false; }
                if (!f->stack[--f->depth]) { ip = instruction.target; }
                break;
            case RETURN:
                if (!depth) { return true; }
                ip = back[--depth];
                break;
            default: return false;
        }
    }
    return false;
}

static bool emit(struct forth *f, enum opcode op, unsigned target, uint64_t value)
{
    if (f->used == CODE) { return false; }
    f->code[f->used++] = (struct instruction){value, (uint16_t)target, (uint8_t)op};
    return true;
}

static bool control(struct forth *f, const char *word)
{
    if (text_equal(word, "if") || text_equal(word, "begin")) {
        if (f->marks_used == CALLS) { return false; }
        bool loop = text_equal(word, "begin");
        f->marks[f->marks_used++] = (struct mark){loop ? LOOP : CONDITIONAL, f->used};
        return loop || emit(f, BRANCH, 0, 0);
    }
    if (!f->marks_used) { return false; }
    struct mark *mark = &f->marks[f->marks_used - 1];
    if (text_equal(word, "else") && mark->kind == CONDITIONAL) {
        unsigned conditional = mark->at;
        *mark = (struct mark){ALTERNATIVE, f->used};
        if (!emit(f, JUMP, 0, 0)) { return false; }
        f->code[conditional].target = (uint16_t)f->used;
        return true;
    }
    if (text_equal(word, "then") && mark->kind != LOOP) {
        f->code[mark->at].target = (uint16_t)f->used;
        --f->marks_used;
        return true;
    }
    if (text_equal(word, "until") && mark->kind == LOOP) {
        --f->marks_used;
        return emit(f, BRANCH, mark->at, 0);
    }
    return false;
}

static int token(const char **cursor, char out[NAME])
{
    const char *p = *cursor;
    for (;;) {
        while (*p && (unsigned char)*p <= 32) { ++p; }
        if (*p != '\\') { break; }
        while (*p && *p != '\n') { ++p; }
    }
    if (!*p) {
        *cursor = p;
        return 0;
    }
    unsigned length = 0;
    while ((unsigned char)*p > 32) {
        char c = *p++;
        if (length == NAME - 1 || (unsigned char)c > 126) { return -1; }
        out[length++] = c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c;
    }
    out[length] = 0;
    *cursor = p;
    return 1;
}

static bool decimal(const char *p, uint64_t *value)
{
    bool negative = *p == '-';
    if (negative) { ++p; }
    if (!*p) { return false; }
    uint64_t number = 0, limit = negative ? 1ULL << 63 : INT64_MAX;
    while (*p) {
        unsigned digit = (unsigned)(*p++ - '0');
        if (digit > 9 || number > (limit - digit) / 10) { return false; }
        number = 10 * number + digit;
    }
    *value = negative ? 0 - number : number;
    return true;
}

static bool word(struct forth *f, const char *name)
{
    uint64_t value;
    if (decimal(name, &value)) { return f->definition ? emit(f, LITERAL, 0, value) : push(f, value); }
    for (unsigned i = f->words_used; i > 0; --i) {
        const struct word *w = &f->words[i - 1];
        if (text_equal(name, w->name)) { return f->definition ? emit(f, CALL, w->entry, 0) : execute(f, w->entry); }
    }
    for (unsigned i = 0; i < sizeof(primitives) / sizeof(primitives[0]); ++i) {
        if (text_equal(name, primitives[i])) { return f->definition ? emit(f, PRIMITIVE, i, 0) : primitive(f, i); }
    }
    if (f->definition && text_equal(name, "recurse")) { return emit(f, CALL, f->words[f->words_used].entry, 0); }
    return f->definition && control(f, name);
}

static bool evaluate(struct forth *f, const char *source)
{
    char name[NAME];
    int result;
    while ((result = token(&source, name)) > 0) {
        if (text_equal(name, ":")) {
            if (f->definition || f->words_used == WORDS || token(&source, name) != 1 || name[0] < 'a' ||
                name[0] > 'z') {
                return false;
            }
            struct word *w = &f->words[f->words_used];
            (void)strlcpy(w->name, name, sizeof(w->name));
            w->entry = f->used;
            f->definition = true;
        } else if (text_equal(name, ";")) {
            if (!f->definition || f->marks_used || !emit(f, RETURN, 0, 0)) { return false; }
            ++f->words_used;
            f->definition = false;
        } else if (!word(f, name)) {
            uos_puts("forth: cannot evaluate ");
            uos_puts(name);
            uos_puts("\n");
            return false;
        }
    }
    return !result;
}

static int run_file(struct forth *f)
{
    int64_t file = text_open_input(1);
    if (file < 0) { return 1; }
    char *source = malloc(SOURCE + 1);
    size_t bytes = 0;
    bool ok = source != NULL;
    while (ok && bytes <= SOURCE) {
        size_t capacity = SOURCE + 1 - bytes;
        if (capacity > 512) { capacity = 512; }
        int64_t count = uos_read((uint64_t)file, source + bytes, capacity);
        if (count < 0) {
            ok = false;
            break;
        }
        if (!count) { break; }
        bytes += (size_t)count;
    }
    (void)uos_close((uint64_t)file);
    ok = ok && bytes <= SOURCE;
    if (ok) {
        source[bytes] = 0;
        ok = strlen(source) == bytes && evaluate(f, source) && !f->definition;
    }
    free(source);
    return ok ? 0 : 1;
}

static int interactive(struct forth *f)
{
    char input[128];
    uos_puts("OurOS Forth. Define words with : name ... ; and leave with bye.\n");
    for (;;) {
        uos_puts(f->definition ? "compile> " : "forth> ");
        int64_t count = uos_readline(input, sizeof(input));
        if (count == UOS_EOF || count == UOS_EINTR) { return 0; }
        if (count == UOS_ERROR) {
            uos_puts("forth: input rejected\n");
            continue;
        }
        if (count < 0) { return 1; }
        if (text_equal(input, "bye")) { return 0; }
        if (!evaluate(f, input)) {
            if (f->definition) { f->used = f->words[f->words_used].entry; }
            f->definition = false;
            f->marks_used = f->depth = 0;
            uos_puts("forth: line rejected\n");
        }
    }
}

int app_main(void)
{
    int64_t argc = uos_argc();
    if (argc < 1 || argc > 2) {
        uos_puts("Usage: forth [FILE]\n");
        return 2;
    }
    struct forth *f = calloc(1, sizeof(*f));
    if (!f) { return 1; }
    int result = argc == 2 ? run_file(f) : interactive(f);
    free(f);
    if (result) { uos_puts("forth: input or execution failed\n"); }
    return result;
}
