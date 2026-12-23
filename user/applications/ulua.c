#include "user.h"
#include "libc.h"
#include "tls_net.h"
#include "tcp_io.h"

enum {
    SOURCE_MAX = 16384,
    CODE_MAX = 2048,
    STRING_MAX = 16384,
    VALUES = 1024,
    BINDINGS = 512,
    STACK_MAX = 128,
    CALL_MAX = 32,
    DEPTH_MAX = 48
};
enum token { END, LEFT, RIGHT, WORD, STRING, NUMBER };
enum opcode { PUSH, GET, ENTER, STORE, LEAVE, FUNCTION, CALL, RETURN, JUMP, FALSE_JUMP, DROP, BUILTIN, HALT };
enum type { NIL, INTEGER, TEXT, LIST, DICT, CLOSURE };
enum builtin { ADD, SUB, MUL, EQUAL, LESS, PRINT, CONCAT, MAKE_LIST, MAKE_DICT, INDEX, LENGTH, READ, WRITE, TCP };
struct value {
    enum type type;
    int64_t number;
    unsigned a, b;
};
struct instruction {
    enum opcode op;
    unsigned a, b;
    struct value value;
};
struct binding {
    unsigned name, parent;
    struct value value;
};
struct call {
    unsigned pc, env, base;
};
static char source[SOURCE_MAX + 1], strings[STRING_MAX];
static struct instruction code[CODE_MAX];
static struct value objects[VALUES], stack[STACK_MAX];
static struct binding bindings[BINDINGS];
static struct call calls[CALL_MAX];
static unsigned used, at, interned = 1, object_end, binding_end, top, frames, line = 1;
static struct {
    enum token kind;
    unsigned text;
    int64_t number;
} current;
static const char *error;

static bool fail(const char *message)
{
    if (!error) { error = message; }
    return false;
}

static unsigned keep_string(const char *data, size_t length)
{
    for (unsigned offset = 0; offset < interned; offset += (unsigned)strlen(strings + offset) + 1) {
        if (strlen(strings + offset) == length && !memcmp(strings + offset, data, length)) { return offset; }
    }
    if (length >= STRING_MAX - interned) {
        fail("string pool exhausted");
        return 0;
    }
    unsigned start = interned;
    memcpy(strings + start, data, length);
    strings[start + length] = 0;
    interned += (unsigned)length + 1;
    return start;
}

static bool separator(char c)
{ return !c || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '(' || c == ')' || c == ';'; }

static bool next(void)
{
    while (source[at] && separator(source[at]) && source[at] != '(' && source[at] != ')') {
        if (source[at] == ';') {
            while (source[at] && source[at] != '\n') { ++at; }
        } else if (source[at++] == '\n') {
            ++line;
        }
    }
    char c = source[at];
    if (!c) {
        current.kind = END;
        return true;
    }
    if (c == '(' || c == ')') {
        ++at;
        current.kind = c == '(' ? LEFT : RIGHT;
        return true;
    }
    if (c == '"') {
        char literal[4096];
        size_t length = 0;
        ++at;
        while (source[at] && source[at] != '"' && length < sizeof(literal)) {
            c = source[at++];
            if (c == '\n') { ++line; }
            if (c == '\\') {
                c = source[at++];
                if (c == 'n') {
                    c = '\n';
                } else if (c == 't') {
                    c = '\t';
                } else if (c != '"' && c != '\\') {
                    return fail("invalid string escape");
                }
            }
            literal[length++] = c;
        }
        if (source[at] != '"') { return fail("unterminated or oversized string"); }
        ++at;
        current.kind = STRING;
        current.text = keep_string(literal, length);
        return !error;
    }
    unsigned begin = at;
    while (!separator(source[at])) { ++at; }
    current.text = keep_string(source + begin, at - begin);
    current.kind = WORD;
    const char *text = strings + current.text;
    const char *digits = *text == '-' ? text + 1 : text;
    if (*digits >= '0' && *digits <= '9') {
        bool negative = *text == '-';
        uint64_t magnitude = 0, limit = (uint64_t)INT64_MAX + negative;
        for (; *digits; ++digits) {
            if (*digits < '0' || *digits > '9' || magnitude > (limit - (unsigned)(*digits - '0')) / 10) {
                return fail("invalid or out-of-range integer");
            }
            magnitude = magnitude * 10 + (unsigned)(*digits - '0');
        }
        current.kind = NUMBER;
        current.number = negative ? magnitude == limit ? INT64_MIN : -(int64_t)magnitude : (int64_t)magnitude;
    }
    return !error;
}

static bool emit(enum opcode op, unsigned a, unsigned b, struct value value)
{
    if (used == CODE_MAX) { return fail("bytecode limit reached"); }
    code[used++] = (struct instruction){op, a, b, value};
    return true;
}

static bool op(enum opcode operation, unsigned a, unsigned b) { return emit(operation, a, b, (struct value){0}); }
static bool close_list(void) { return current.kind == RIGHT ? next() : fail("expected ')'"); }
static bool expression(unsigned depth);

static bool special(const char *name, unsigned depth)
{
    if (!strcmp(name, "let")) {
        if (!next() || current.kind != WORD) { return fail("expected binding name"); }
        unsigned symbol = current.text;
        return next() && op(ENTER, symbol, 0) && expression(depth) && op(STORE, 0, 0) && expression(depth) &&
            op(LEAVE, 0, 0) && close_list();
    }
    if (!strcmp(name, "fn")) {
        if (!next() || current.kind != LEFT || !next() || current.kind != WORD) { return fail("expected (parameter)"); }
        unsigned parameter = current.text, skip = used;
        if (!next() || !close_list() || !op(JUMP, 0, 0)) { return false; }
        if (!expression(depth) || !op(RETURN, 0, 0) || !close_list()) { return false; }
        code[skip].a = used;
        return op(FUNCTION, skip + 1, parameter);
    }
    if (!strcmp(name, "if")) {
        if (!next() || !expression(depth)) { return false; }
        unsigned no = used;
        if (!op(FALSE_JUMP, 0, 0) || !expression(depth)) { return false; }
        unsigned end = used;
        if (!op(JUMP, 0, 0)) { return false; }
        code[no].a = used;
        if (!expression(depth) || !close_list()) { return false; }
        code[end].a = used;
        return true;
    }
    if (!next() || !expression(depth)) { return false; }
    while (current.kind != RIGHT) {
        if (!op(DROP, 0, 0) || !expression(depth)) { return false; }
    }
    return close_list();
}

static bool expression(unsigned depth)
{
    static const char *const names[] = {"add",  "sub",  "mul", "eq",  "lt",   "print", "concat",
                                        "list", "dict", "get", "len", "read", "write", "tcp"};
    if (depth == DEPTH_MAX) { return fail("expression nesting limit reached"); }
    if (current.kind == NUMBER || current.kind == STRING) {
        struct value value = current.kind == NUMBER ? (struct value){INTEGER, current.number, 0, 0}
                                                    : (struct value){TEXT, 0, current.text, 0};
        return emit(PUSH, 0, 0, value) && next();
    }
    if (current.kind == WORD) {
        bool nil = !strcmp(strings + current.text, "nil");
        return op(nil ? PUSH : GET, current.text, 0) && next();
    }
    if (current.kind != LEFT || !next()) { return fail("expected expression"); }
    if (current.kind == WORD) {
        const char *name = strings + current.text;
        if (!strcmp(name, "let") || !strcmp(name, "fn") || !strcmp(name, "if") || !strcmp(name, "begin")) {
            return special(name, depth + 1);
        }
        for (unsigned id = 0; id < sizeof(names) / sizeof(names[0]); ++id) {
            if (strcmp(name, names[id])) { continue; }
            if (!next()) { return false; }
            unsigned count = 0;
            while (current.kind != RIGHT) {
                if (count == 32) { return fail("too many arguments"); }
                if (!expression(depth + 1)) { return false; }
                ++count;
            }
            return op(BUILTIN, id, count) && close_list();
        }
    }
    return expression(depth + 1) && expression(depth + 1) && op(CALL, 0, 0) && close_list();
}

static bool equal(struct value left, struct value right)
{
    if (left.type != right.type) { return false; }
    if (left.type == INTEGER) { return left.number == right.number; }
    return left.a == right.a && left.b == right.b;
}

static size_t length(struct value value) { return value.type == TEXT ? strlen(strings + value.a) : value.b; }

static bool socket_read(const struct value *arg, char *buffer, size_t capacity, size_t *length_out)
{
    struct uos_tcp_peer peer;
    if (!tls_net_peer(strings + arg[0].a, strings + arg[1].a, &peer)) { return false; }
    struct tls_net net = {0};
    if (!tls_net_open(&net, &peer)) { return false; }
    int64_t deadline = uos_time_ms() + 5000;
    bool ok =
        !tcp_write_all(net.socket, strings + arg[2].a, length(arg[2]), deadline) && !uos_tcp_shutdown_write(net.socket);
    size_t total = 0;
    while (ok) {
        char extra;
        size_t chunk = capacity - total;
        if (chunk > UOS_TCP_MAX_BYTES) { chunk = UOS_TCP_MAX_BYTES; }
        int64_t bytes =
            tcp_read_until(net.socket, total < capacity ? buffer + total : &extra, chunk ? chunk : 1, deadline);
        if (!bytes || bytes == UOS_EOF) { break; }
        if (bytes < 0 || total == capacity) {
            ok = false;
            break;
        }
        total += (size_t)bytes;
    }
    tls_net_close(&net);
    *length_out = total;
    return ok;
}

static bool read_file(const char *path, char *buffer, size_t capacity, size_t *length_out)
{
    int64_t file = uos_open(path, UOS_READ);
    if (file < 0) { return false; }
    struct uos_file_info info;
    bool ok = uos_fstat((uint64_t)file, &info) == 0 && info.bytes <= capacity;
    size_t total = 0;
    while (ok && total < info.bytes) {
        size_t chunk = info.bytes - total;
        if (chunk > 512) { chunk = 512; }
        int64_t bytes = uos_read((uint64_t)file, buffer + total, chunk);
        if (bytes <= 0) {
            ok = false;
            break;
        }
        total += (size_t)bytes;
    }
    *length_out = total;
    return uos_close((uint64_t)file) == 0 && ok;
}

static bool builtin(unsigned fn, struct value *arg, unsigned n, struct value *out)
{
    static const unsigned arity[] = {2, 2, 2, 2, 2, 1, 2, 0, 0, 2, 1, 1, 2, 3};
    if (fn != MAKE_LIST && fn != MAKE_DICT && n != arity[fn]) { return fail("incorrect built-in arity"); }
    *out = (struct value){0};
    if (fn == MAKE_LIST || fn == MAKE_DICT) {
        if (n > VALUES - object_end || (fn == MAKE_DICT && n % 2)) { return fail("invalid or oversized container"); }
        if (fn == MAKE_DICT) {
            for (unsigned i = 0; i < n; i += 2) {
                if (arg[i].type != TEXT) { return fail("dictionary keys must be strings"); }
                for (unsigned j = 0; j < i; j += 2) {
                    if (equal(arg[i], arg[j])) { return fail("duplicate dictionary key"); }
                }
            }
        }
        *out = (struct value){fn == MAKE_LIST ? LIST : DICT, 0, object_end, fn == MAKE_LIST ? n : n / 2};
        memcpy(objects + object_end, arg, n * sizeof(*arg));
        object_end += n;
        return true;
    }
    if (fn == INDEX) {
        if (arg[0].type == LIST && arg[1].type == INTEGER) {
            if (arg[1].number >= 0 && (uint64_t)arg[1].number < arg[0].b) {
                *out = objects[arg[0].a + (unsigned)arg[1].number];
            }
        } else if (arg[0].type == DICT && arg[1].type == TEXT) {
            for (unsigned i = 0; i < arg[0].b; ++i) {
                unsigned offset = arg[0].a + 2 * i;
                if (equal(objects[offset], arg[1])) {
                    *out = objects[offset + 1];
                    break;
                }
            }
        } else {
            return fail("expected a list/index or dictionary/key");
        }
        return true;
    }
    if (fn == PRINT) {
        if (arg[0].type == INTEGER) {
            printf("%lld\n", (long long)arg[0].number);
        } else if (arg[0].type == TEXT) {
            printf("%s\n", strings + arg[0].a);
        } else if (arg[0].type == NIL) {
            uos_puts("nil\n");
        } else {
            return fail("print expects a string, integer or nil");
        }
        return true;
    }
    if (fn == EQUAL || fn == LENGTH) {
        if (fn == LENGTH && arg[0].type != TEXT && arg[0].type != LIST && arg[0].type != DICT) {
            return fail("len expects a string or container");
        }
        *out = (struct value){INTEGER, fn == EQUAL ? equal(arg[0], arg[1]) : (int64_t)length(arg[0]), 0, 0};
        return true;
    }
    if (fn <= LESS) {
        if (arg[0].type != INTEGER || arg[1].type != INTEGER) { return fail("expected integers"); }
        int64_t left = arg[0].number, right = arg[1].number, value = left < right;
        bool overflow = fn == ADD ? __builtin_add_overflow(left, right, &value)
            : fn == SUB           ? __builtin_sub_overflow(left, right, &value)
                                  : fn == MUL && __builtin_mul_overflow(left, right, &value);
        if (overflow) { return fail("integer overflow"); }
        *out = (struct value){INTEGER, value, 0, 0};
        return true;
    }
    for (unsigned i = 0; i < n; ++i) {
        if (arg[i].type != TEXT) { return fail("expected strings"); }
    }
    char buffer[4096];
    size_t bytes = 0;
    if (fn == READ && !read_file(strings + arg[0].a, buffer, sizeof(buffer), &bytes)) {
        return fail("file read failed");
    }
    if (fn == WRITE) {
        return uos_replace(strings + arg[0].a, strings + arg[1].a, length(arg[1])) == (int64_t)length(arg[1]) ||
            fail("file write failed");
    }
    if (fn == TCP && !socket_read(arg, buffer, sizeof(buffer), &bytes)) { return fail("TCP exchange failed"); }
    if (fn == CONCAT) {
        size_t left = length(arg[0]), right = length(arg[1]);
        if (left + right > sizeof(buffer)) { return fail("string too long"); }
        memcpy(buffer, strings + arg[0].a, left);
        memcpy(buffer + left, strings + arg[1].a, right);
        bytes = left + right;
    }
    if (memchr(buffer, 0, bytes)) { return fail("binary data is not a script string"); }
    *out = (struct value){TEXT, 0, keep_string(buffer, bytes), 0};
    return !error;
}

static bool push(struct value value)
{
    if (top == STACK_MAX) { return fail("operand stack exhausted"); }
    stack[top++] = value;
    return true;
}

static unsigned bind(unsigned symbol, unsigned env, struct value value)
{
    if (binding_end + 1 == BINDINGS) {
        fail("binding pool exhausted");
        return 0;
    }
    bindings[++binding_end] = (struct binding){symbol, env, value};
    return binding_end;
}

static bool execute(void)
{
    unsigned pc = 0, env = 0;
    for (unsigned step = 0; step < 100000 && pc < used && !error; ++step) {
        const struct instruction *op = &code[pc++];
        switch (op->op) {
            case PUSH: push(op->value); break;
            case GET: {
                unsigned found = env;
                while (found && bindings[found].name != op->a) { found = bindings[found].parent; }
                if (!found) { return fail("unknown variable"); }
                push(bindings[found].value);
                break;
            }
            case ENTER: env = bind(op->a, env, (struct value){0}); break;
            case STORE: bindings[env].value = stack[--top]; break;
            case LEAVE: env = bindings[env].parent; break;
            case FUNCTION: push((struct value){CLOSURE, op->b, op->a, env}); break;
            case CALL: {
                struct value argument = stack[--top], callee = stack[--top];
                if (callee.type != CLOSURE || frames == CALL_MAX) {
                    return fail("expected a function or call depth exhausted");
                }
                calls[frames++] = (struct call){pc, env, top};
                env = bind((unsigned)callee.number, callee.b, argument);
                pc = callee.a;
                break;
            }
            case RETURN: {
                struct value result = stack[--top];
                struct call caller = calls[--frames];
                pc = caller.pc;
                env = caller.env;
                top = caller.base;
                push(result);
                break;
            }
            case JUMP: pc = op->a; break;
            case FALSE_JUMP: {
                struct value value = stack[--top];
                if (value.type == NIL || (value.type == INTEGER && !value.number)) { pc = op->a; }
                break;
            }
            case DROP: --top; break;
            case BUILTIN: {
                struct value result;
                top -= op->b;
                if (!builtin(op->a, stack + top, op->b, &result)) { return false; }
                push(result);
                break;
            }
            case HALT: return true;
        }
    }
    return fail("instruction budget exhausted");
}

int app_main(void)
{
    char path[256];
    size_t size;
    if (uos_argc() != 2 || uos_arg(1, path, sizeof(path)) <= 0) {
        uos_puts("Usage: ulua SCRIPT (OurOS Mini-Script)\n");
        return 2;
    }
    if (!read_file(path, source, SOURCE_MAX, &size) || memchr(source, 0, size)) {
        uos_puts("ulua: could not read script text\n");
        return 1;
    }
    source[size] = 0;
    if (!next() || !expression(0) || current.kind != END || !op(HALT, 0, 0)) {
        printf("ulua:%u: %s\n", line, error ? error : "expected a single top-level expression");
        return 1;
    }
    if (!execute()) {
        printf("ulua: %s\n", error);
        return 1;
    }
    return 0;
}
