
#include "native_object.h"
#include "wasm_numeric.h"
#include "tcp_io.h"
#include "wasi_host.h"

enum {
    TYPES = 64,
    FUNCS = 64,
    GLOBALS = 64,
    LOCALS = 128,
    STACK = 1024,
    BLOCKS = 48,
    INSTRUCTIONS = 8192,
    EXPORTS = 96,
    MAX_PAGES = 16,
    WASM_PAGE = 65536,
    MAX_MODULE = 131072,
    MAX_TICKS = 3000000,
    TABLE = 256,
    BRANCHES = 4096,
    I32 = WASM_I32,
    I64 = WASM_I64,
    F32 = WASM_F32,
    F64 = WASM_F64,
    EMPTY = 0x40
};
enum { IMPORT_WRITE = 1, IMPORT_READ, IMPORT_CLOSE, IMPORT_EXIT, IMPORT_ARGS, IMPORT_ARGSIZE, IMPORT_CLOCK };
enum {
    W_UNREACHABLE = 0,
    W_NOP,
    W_BLOCK,
    W_LOOP,
    W_IF,
    W_ELSE,
    W_END = 0x0b,
    W_BR,
    W_BR_IF,
    W_BR_TABLE,
    W_RETURN,
    W_CALL,
    W_INDIRECT,
    W_DROP = 0x1a,
    W_SELECT,
    W_LOCAL_GET = 0x20,
    W_LOCAL_SET,
    W_LOCAL_TEE,
    W_GLOBAL_GET,
    W_GLOBAL_SET,
    W_SIZE = 0x3f,
    W_GROW,
    W_CONST,
    W_I64_CONST,
    W_F32_CONST,
    W_F64_CONST
};
struct cursor {
    const unsigned char *p, *end;
    bool bad;
};
struct code {
    uint32_t a, b;
    uint8_t op, arity;
};
struct type {
    uint8_t parameters, result, param[16];
};
struct function {
    unsigned type, first, end, locals, import;
};
struct label {
    unsigned base, at;
    uint8_t kind, result;
    bool dead, has_else;
};
struct memory {
    uint8_t *data;
    unsigned pages, max;
    bool declared;
};
static struct type types[TYPES];
static struct function funcs[FUNCS];
static struct code program[INSTRUCTIONS];
static struct memory memory;
static unsigned type_count, function_count, import_count, code_count, global_count, entry = UINT32_MAX,
                                                                                    start = UINT32_MAX;
static uint64_t globals[GLOBALS];
static uint8_t global_type[GLOBALS];
static bool global_mut[GLOBALS], terminated, instantiate_error;
static bool table_declared;
static unsigned table_size, branch_count;
static uint16_t table[TABLE], branches[BRANCHES];
static unsigned exit_code, fuel = MAX_TICKS;
static unsigned char module[MAX_MODULE];
static int64_t files[2] = {-1, -1};
static bool closed[4], clock_allowed, stdin_allowed, wasi_mode;
enum { WASI_BASE = 64 }; /* import ids past this are WASI preview 1 calls (task 608) */
static int64_t tcp_socket = -1, tcp_deadline;
static struct uos_tcp_peer allowed_peer;

enum { JIT_LOCALS = 8, JIT_STACK = 8, JIT_BYTES = 4096, JIT_FUNCTIONS = 16 };
typedef uint32_t (*jit_entry)(const uint64_t *);
static jit_entry native[FUNCS];
static unsigned native_count, native_calls, interpreted_calls;
static _Alignas(4) uint8_t machine[JIT_BYTES];

#if defined(__aarch64__)
static uint32_t move_w(unsigned dst, unsigned src) { return 0x2a0003e0u | (src << 16) | dst; }
#elif defined(__x86_64__)
static unsigned emit_x86(unsigned pos, const uint8_t *src, unsigned len)
{
    if (pos + len > JIT_BYTES) { return JIT_BYTES + 1; }
    memcpy(machine + pos, src, len);
    return pos + len;
}
#elif defined(__riscv) && __riscv_xlen == 64
static uint32_t rv_r(unsigned f7, unsigned rs2, unsigned rs1, unsigned f3, unsigned rd, unsigned op)
{ return (f7 << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op; }

static uint32_t rv_i(uint32_t imm, unsigned rs1, unsigned f3, unsigned rd, unsigned op)
{ return ((imm & 0xfffu) << 20) | (rs1 << 15) | (f3 << 12) | (rd << 7) | op; }

static uint32_t rv_s(uint32_t imm, unsigned rs2, unsigned rs1, unsigned f3, unsigned op)
{ return (((imm >> 5) & 0x7fu) << 25) | (rs2 << 20) | (rs1 << 15) | (f3 << 12) | ((imm & 0x1fu) << 7) | op; }

static uint32_t rv_u(uint32_t imm, unsigned rd, unsigned op) { return (imm & 0xfffff000u) | (rd << 7) | op; }
#endif

static unsigned compile_i32(const struct function *fn)
{
    const struct type *type = &types[fn->type];
    if (fn->import || type->result != I32 || fn->locals > JIT_LOCALS) { return 0; }
    for (unsigned i = 0; i < type->parameters; ++i) {
        if (type->param[i] != I32) { return 0; }
    }
#if defined(__aarch64__)
    enum { JIT_WORDS = JIT_BYTES / 4 };
    uint32_t *code = (uint32_t *)(void *)machine;
    unsigned words = 0, depth = 0;
    for (unsigned i = 0; i < fn->locals; ++i) {
        code[words++] = i < type->parameters ? 0xb9400000u | ((2 * i) << 10) | (i + 2) : move_w(i + 2, 31);
    }
    for (unsigned pc = fn->first; pc < fn->end; ++pc) {
        if (words > JIT_WORDS - 3) { return 0; }
        const struct code *in = &program[pc];
        unsigned top = 10 + depth;
        switch (in->op) {
            case W_END:
                if (pc + 1 != fn->end || depth != 1) { return 0; }
                code[words++] = move_w(0, 10);
                code[words++] = 0xd65f03c0u;
                return words * 4u;
            case W_CONST:
            case W_LOCAL_GET:
                if (depth == JIT_STACK) { return 0; }
                if (in->op == W_CONST) {
                    code[words++] = 0x52800000u | ((in->a & 0xffff) << 5) | top;
                    if (in->a >> 16) { code[words++] = 0x72a00000u | ((in->a >> 16) << 5) | top; }
                } else {
                    code[words++] = move_w(top, in->a + 2);
                }
                ++depth;
                break;
            case W_LOCAL_SET:
            case W_LOCAL_TEE:
            case W_DROP:
                if (!depth) { return 0; }
                if (in->op != W_DROP) { code[words++] = move_w(in->a + 2, top - 1); }
                if (in->op != W_LOCAL_TEE) { --depth; }
                break;
            case W_NOP: break;
            default: {
                static const uint32_t operations[] = {[0x6a] = 0x0b000000, [0x6b] = 0x4b000000, [0x6c] = 0x1b007c00,
                                                      [0x71] = 0x0a000000, [0x72] = 0x2a000000, [0x73] = 0x4a000000,
                                                      [0x74] = 0x1ac02000, [0x75] = 0x1ac02800, [0x76] = 0x1ac02400,
                                                      [0x78] = 0x1ac02c00};
                if (depth < 2 || in->op >= sizeof(operations) / sizeof(*operations) || !operations[in->op]) {
                    return 0;
                }
                unsigned left = top - 2, right = top - 1;
                code[words++] = operations[in->op] | (right << 16) | (left << 5) | left;
                --depth;
                break;
            }
        }
    }
    return 0;
#elif defined(__x86_64__)
    static const uint8_t prologue[] = {0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xec, 40};
    unsigned pos = emit_x86(0, prologue, sizeof(prologue)), depth = 0;
    for (unsigned i = 0; i < fn->locals; ++i) {
        if (i < type->parameters) {
            uint8_t load[] = {0x8b, 0x47, (uint8_t)(8u * i), 0x89, 0x44, 0x24, (uint8_t)(4u * i)};
            pos = emit_x86(pos, load, sizeof(load));
        } else {
            uint8_t zero[] = {0xc7, 0x44, 0x24, (uint8_t)(4u * i), 0, 0, 0, 0};
            pos = emit_x86(pos, zero, sizeof(zero));
        }
        if (pos > JIT_BYTES) { return 0; }
    }
    for (unsigned pc = fn->first; pc < fn->end; ++pc) {
        const struct code *in = &program[pc];
        unsigned top = depth;
        switch (in->op) {
            case W_END: {
                if (pc + 1 != fn->end || depth != 1) { return 0; }
                static const uint8_t epilogue[] = {0x44, 0x89, 0xc0, 0x48, 0x83, 0xc4, 40,   0x41,
                                                   0x5f, 0x41, 0x5e, 0x41, 0x5d, 0x41, 0x5c, 0xc3};
                pos = emit_x86(pos, epilogue, sizeof(epilogue));
                return pos <= JIT_BYTES ? pos : 0;
            }
            case W_CONST:
            case W_LOCAL_GET:
                if (depth == JIT_STACK) { return 0; }
                if (in->op == W_CONST) {
                    uint32_t v = in->a;
                    uint8_t mov[] = {0x41,
                                     (uint8_t)(0xb8u + top),
                                     (uint8_t)v,
                                     (uint8_t)(v >> 8),
                                     (uint8_t)(v >> 16),
                                     (uint8_t)(v >> 24)};
                    pos = emit_x86(pos, mov, sizeof(mov));
                } else {
                    uint8_t get[] = {0x44, (uint8_t)0x8b, (uint8_t)(0x44u | (top << 3)), 0x24, (uint8_t)(4u * in->a)};
                    pos = emit_x86(pos, get, sizeof(get));
                }
                ++depth;
                break;
            case W_LOCAL_SET:
            case W_LOCAL_TEE:
            case W_DROP:
                if (!depth) { return 0; }
                if (in->op != W_DROP) {
                    uint8_t put[] = {0x44, 0x89, (uint8_t)(0x44u | ((top - 1u) << 3)), 0x24, (uint8_t)(4u * in->a)};
                    pos = emit_x86(pos, put, sizeof(put));
                }
                if (in->op != W_LOCAL_TEE) { --depth; }
                break;
            case W_NOP: break;
            default: {
                static const uint8_t alu_op[] = {
                    [0x6a] = 0x01, [0x6b] = 0x29, [0x71] = 0x21, [0x72] = 0x09, [0x73] = 0x31};
                static const uint8_t shift_ext[] = {[0x74] = 0xe0, [0x75] = 0xf8, [0x76] = 0xe8, [0x78] = 0xc8};
                if (depth < 2) { return 0; }
                unsigned left = top - 2, right = top - 1;
                if (in->op == 0x6c) {
                    uint8_t mul[] = {0x45, 0x0f, 0xaf, (uint8_t)(0xc0u | (left << 3) | right)};
                    pos = emit_x86(pos, mul, sizeof(mul));
                } else if (in->op < sizeof(alu_op) && alu_op[in->op]) {
                    uint8_t insn[] = {0x45, alu_op[in->op], (uint8_t)(0xc0u | (right << 3) | left)};
                    pos = emit_x86(pos, insn, sizeof(insn));
                } else if (in->op < sizeof(shift_ext) && shift_ext[in->op]) {
                    uint8_t sh[] = {0x44, 0x89, (uint8_t)(0xc1u | (right << 3)),
                                    0x41, 0xd3, (uint8_t)(shift_ext[in->op] | left)};
                    pos = emit_x86(pos, sh, sizeof(sh));
                } else {
                    return 0;
                }
                --depth;
                break;
            }
        }
        if (pos > JIT_BYTES) { return 0; }
    }
    return 0;
#elif defined(__riscv) && __riscv_xlen == 64
    enum { JIT_WORDS = JIT_BYTES / 4 };
    static const uint8_t stack_reg[JIT_STACK] = {5, 6, 7, 11, 12, 13, 14, 15};
    uint32_t *code = (uint32_t *)(void *)machine;
    unsigned words = 0, depth = 0;
    code[words++] = rv_i((uint32_t)-64, 2, 0, 2, 0x13);
    for (unsigned i = 0; i < JIT_LOCALS; ++i) { code[words++] = rv_s(8u * i, 18u + i, 2, 3, 0x23); }
    for (unsigned i = 0; i < fn->locals; ++i) {
        code[words++] = i < type->parameters ? rv_i(8u * i, 10, 2, 18u + i, 0x03) : rv_i(0, 0, 0, 18u + i, 0x13);
    }
    for (unsigned pc = fn->first; pc < fn->end; ++pc) {
        if (words > JIT_WORDS - 12) { return 0; }
        const struct code *in = &program[pc];
        switch (in->op) {
            case W_END:
                if (pc + 1 != fn->end || depth != 1) { return 0; }
                code[words++] = rv_i(0, stack_reg[0], 0, 10, 0x1b);
                for (unsigned i = 0; i < JIT_LOCALS; ++i) { code[words++] = rv_i(8u * i, 2, 3, 18u + i, 0x03); }
                code[words++] = rv_i(64, 2, 0, 2, 0x13);
                code[words++] = rv_i(0, 1, 0, 0, 0x67);
                return words * 4u;
            case W_CONST:
            case W_LOCAL_GET: {
                if (depth == JIT_STACK) { return 0; }
                unsigned dst = stack_reg[depth];
                if (in->op == W_CONST) {
                    int32_t lo = (int32_t)((in->a & 0xfffu) ^ 0x800u) - 0x800;
                    uint32_t hi = in->a - (uint32_t)lo;
                    if (hi) {
                        code[words++] = rv_u(hi, dst, 0x37);
                        if (lo) { code[words++] = rv_i((uint32_t)lo, dst, 0, dst, 0x1b); }
                    } else {
                        code[words++] = rv_i((uint32_t)lo, 0, 0, dst, 0x1b);
                    }
                } else {
                    code[words++] = rv_i(0, 18u + in->a, 0, dst, 0x13);
                }
                ++depth;
                break;
            }
            case W_LOCAL_SET:
            case W_LOCAL_TEE:
            case W_DROP:
                if (!depth) { return 0; }
                if (in->op != W_DROP) { code[words++] = rv_i(0, stack_reg[depth - 1], 0, 18u + in->a, 0x13); }
                if (in->op != W_LOCAL_TEE) { --depth; }
                break;
            case W_NOP: break;
            default: {
                if (depth < 2) { return 0; }
                unsigned left = stack_reg[depth - 2], right = stack_reg[depth - 1];
                switch (in->op) {
                    case 0x6a: code[words++] = rv_r(0x00, right, left, 0, left, 0x3b); break;
                    case 0x6b: code[words++] = rv_r(0x20, right, left, 0, left, 0x3b); break;
                    case 0x6c: code[words++] = rv_r(0x01, right, left, 0, left, 0x3b); break;
                    case 0x71: code[words++] = rv_r(0x00, right, left, 7, left, 0x33); break;
                    case 0x72: code[words++] = rv_r(0x00, right, left, 6, left, 0x33); break;
                    case 0x73: code[words++] = rv_r(0x00, right, left, 4, left, 0x33); break;
                    case 0x74: code[words++] = rv_r(0x00, right, left, 1, left, 0x3b); break;
                    case 0x75: code[words++] = rv_r(0x20, right, left, 5, left, 0x3b); break;
                    case 0x76: code[words++] = rv_r(0x00, right, left, 5, left, 0x3b); break;
                    case 0x78:
                        code[words++] = rv_r(0x00, right, left, 5, 28, 0x3b);
                        code[words++] = rv_r(0x20, right, 0, 0, 29, 0x3b);
                        code[words++] = rv_r(0x00, 29, left, 1, 29, 0x3b);
                        code[words++] = rv_r(0x00, 29, 28, 6, left, 0x33);
                        break;
                    default: return 0;
                }
                --depth;
                break;
            }
        }
    }
    return 0;
#else
    (void)fn;
    return 0;
#endif
}

static void prepare_jit(void)
{
    for (unsigned i = 0; i < function_count && native_count < JIT_FUNCTIONS; ++i) {
        unsigned bytes = compile_i32(&funcs[i]);
        if (!bytes) { continue; }
        int64_t address =
            uos_mmap(NULL, sizeof(machine), UOS_READ | UOS_WRITE, UOS_MAP_PRIVATE | UOS_MAP_ANON | UOS_MAP_JIT, 0, 0);
        if (address < 0) { return; }
        void *code = (void *)(uintptr_t)address;
        memcpy(code, machine, bytes);
        if (uos_mprotect(code, sizeof(machine), UOS_READ | UOS_PROT_EXEC)) {
            (void)uos_munmap(code, sizeof(machine));
            return;
        }
        native[i] = (jit_entry)(uintptr_t)code;
        ++native_count;
    }
}

static void profile_counter(const char *label, uint64_t value)
{
    char digits[22];
    unsigned at = sizeof(digits) - 1;
    digits[at] = 0;
    do {
        digits[--at] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    uos_puts(label);
    uos_puts(digits + at);
}

static uint8_t byte(struct cursor *c)
{
    if (c->p == c->end) {
        c->bad = true;
        return 0;
    }
    return *c->p++;
}

static uint32_t integer(struct cursor *c, bool signed_value)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < 5; ++i) {
        unsigned b = byte(c), payload = b & 127;
        if (i == 4) {
            unsigned upper = payload & 0x70;
            if (signed_value ? (upper != ((payload & 8) ? 0x70 : 0)) : (payload > 15)) {
                c->bad = true;
                return 0;
            }
        }
        value |= (uint32_t)payload << (7 * i);
        if (!(b & 128)) {
            unsigned bits = 7 * (i + 1);
            if (signed_value && bits < 32 && (b & 64)) { value |= UINT32_MAX << bits; }
            return value;
        }
    }
    c->bad = true;
    return 0;
}

static uint32_t u32(struct cursor *c) { return integer(c, false); }

static uint64_t i64(struct cursor *c)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 10; ++i) {
        unsigned bits = byte(c), payload = bits & 127;
        if (i == 9 && payload != 0 && payload != 127) { break; }
        value |= (uint64_t)payload << (7 * i);
        if (!(bits & 128)) {
            unsigned used = 7 * (i + 1);
            if (used < 64 && (bits & 64)) { value |= UINT64_MAX << used; }
            return value;
        }
    }
    c->bad = true;
    return 0;
}

static bool is_value(unsigned type) { return type >= F64 && type <= I32; }

static uint64_t constant(struct cursor *c, unsigned op)
{
    if (op == W_CONST) { return integer(c, true); }
    if (op == W_I64_CONST) { return i64(c); }
    uint64_t bits = 0;
    unsigned count = op == W_F32_CONST ? 4 : 8;
    for (unsigned i = 0; i < count; ++i) { bits |= (uint64_t)byte(c) << (8 * i); }
    return bits;
}

static struct cursor take(struct cursor *source, size_t bytes)
{
    if (source->bad || bytes > (size_t)(source->end - source->p)) {
        source->bad = true;
        return (struct cursor){source->p, source->p, true};
    }
    struct cursor result = {source->p, source->p + bytes, false};
    source->p += bytes;
    return result;
}

static struct cursor name(struct cursor *c)
{
    uint32_t bytes = u32(c);
    struct cursor text = take(c, bytes);
    for (const unsigned char *at = text.p; at < text.end;) {
        unsigned first = *at++;
        if (first < 128) { continue; }
        unsigned need = first >= 0xf0 ? 3 : first >= 0xe0 ? 2 : 1;
        if (first < 0xc2 || first > 0xf4 || (size_t)(text.end - at) < need) {
            c->bad = true;
            break;
        }
        unsigned next = *at;
        if ((first == 0xe0 && next < 0xa0) || (first == 0xed && next >= 0xa0) || (first == 0xf0 && next < 0x90) ||
            (first == 0xf4 && next >= 0x90)) {
            c->bad = true;
            break;
        }
        while (need--) {
            if ((*at++ & 0xc0) != 0x80) { c->bad = true; }
        }
    }
    return text;
}
static bool word(struct cursor text, const char *literal)
{
    size_t n = strlen(literal);
    return !text.bad && n == (size_t)(text.end - text.p) && !memcmp(text.p, literal, n);
}

static bool within(uint32_t offset, uint64_t size)
{
    uint64_t bytes = (uint64_t)memory.pages * WASM_PAGE;
    return memory.declared && offset <= bytes && size <= bytes - offset;
}

static bool read_types(struct cursor *c)
{
    type_count = u32(c);
    if (type_count > TYPES) { return false; }
    for (unsigned i = 0; i < type_count; ++i) {
        if (byte(c) != 0x60) { return false; }
        unsigned n = u32(c);
        if (n > 16) { return false; }
        struct type *type = &types[i];
        type->parameters = (uint8_t)n;
        for (unsigned j = 0; j < n; ++j) {
            type->param[j] = byte(c);
            if (!is_value(type->param[j])) { return false; }
        }
        unsigned result = u32(c);
        if (result > 1) { return false; }
        if (result) {
            type->result = byte(c);
            if (!is_value(type->result)) { return false; }
        }
    }
    return !c->bad;
}

static bool read_imports(struct cursor *c)
{
    static const struct {
        const char *name;
        unsigned in, out;
    } imports[] = {{"fd_write", 4, 1}, {"fd_read", 4, 1},        {"fd_close", 1, 1},      {"proc_exit", 1, 0},
                   {"args_get", 2, 1}, {"args_sizes_get", 2, 1}, {"clock_time_get", 3, 1}};
    import_count = u32(c);
    if (import_count > FUNCS) { return false; }
    for (unsigned i = 0; i < import_count; ++i) {
        struct cursor ns = name(c);
        struct cursor function_name = name(c);
        if ((!word(ns, "wasi_snapshot_preview1") && !word(ns, "wasi_unstable")) || byte(c)) { return false; }
        unsigned type = u32(c);
        if (type >= type_count) { return false; }
        if (wasi_mode) {
            const char *signature;
            bool returns;
            unsigned call = function_name.bad
                ? 0
                : wasi_import(function_name.p, (size_t)(function_name.end - function_name.p), &signature, &returns);
            if (!call || types[type].parameters != strlen(signature) || types[type].result != (returns ? I32 : 0)) {
                return false;
            }
            for (unsigned p = 0; p < types[type].parameters; ++p) {
                if (types[type].param[p] != (signature[p] == 'I' ? I64 : I32)) { return false; }
            }
            funcs[i] = (struct function){.type = type, .import = WASI_BASE + call};
            continue;
        }
        unsigned id = 0;
        while (id < sizeof(imports) / sizeof(*imports) && !word(function_name, imports[id].name)) { ++id; }
        if (id == sizeof(imports) / sizeof(*imports) || types[type].parameters != imports[id].in ||
            types[type].result != (imports[id].out ? I32 : 0)) {
            return false;
        }
        for (unsigned p = 0; p < types[type].parameters; ++p) {
            if (types[type].param[p] != (id + 1 == IMPORT_CLOCK && p == 1 ? I64 : I32)) { return false; }
        }
        funcs[i] = (struct function){.type = type, .import = id + 1};
    }
    function_count = import_count;
    return !c->bad;
}

static bool read_functions(struct cursor *c)
{
    unsigned n = u32(c);
    if (n > FUNCS - import_count) { return false; }
    function_count = import_count + n;
    for (unsigned i = import_count; i < function_count; ++i) {
        unsigned type = u32(c);
        if (type >= type_count) { return false; }
        funcs[i].type = type;
    }
    return !c->bad;
}

static bool read_memory(struct cursor *c)
{
    unsigned n = u32(c);
    if (!n) { return !c->bad; }
    if (n != 1) { return false; }
    unsigned flags = u32(c), pages = u32(c), max = flags == 1 ? u32(c) : MAX_PAGES;
    if (flags > 1 || pages > max || pages > MAX_PAGES || max > 65536) { return false; }
    if (max > MAX_PAGES) { max = MAX_PAGES; }
    int64_t address =
        max ? uos_mmap(NULL, max * WASM_PAGE, UOS_READ | UOS_WRITE, UOS_MAP_ANON | UOS_MAP_PRIVATE, 0, 0) : 0;
    if (address < 0) { return false; }
    memory = (struct memory){(void *)(uintptr_t)address, pages, max, true};
    return !c->bad;
}

static bool read_table(struct cursor *c)
{
    unsigned n = u32(c);
    if (!n) { return !c->bad; }
    if (n != 1 || byte(c) != 0x70) { return false; }
    unsigned flags = u32(c), min = u32(c), max = flags == 1 ? u32(c) : TABLE;
    if (flags > 1 || min > max || min > TABLE) { return false; }
    table_declared = true;
    table_size = min;
    return !c->bad;
}

static bool const_expr(struct cursor *c, unsigned type, uint64_t *value)
{
    unsigned op = W_CONST + I32 - type;
    if (byte(c) != op) { return false; }
    *value = constant(c, op);
    return byte(c) == W_END && !c->bad;
}

static bool read_globals(struct cursor *c)
{
    global_count = u32(c);
    if (global_count > GLOBALS) { return false; }
    for (unsigned i = 0; i < global_count; ++i) {
        global_type[i] = byte(c);
        if (!is_value(global_type[i])) { return false; }
        unsigned mutable = byte(c);
        if (mutable > 1 || !const_expr(c, global_type[i], &globals[i])) { return false; }
        global_mut[i] = mutable != 0;
    }
    return !c->bad;
}

static bool read_exports(struct cursor *c)
{
    struct cursor names[EXPORTS];
    unsigned count = u32(c), main = UINT32_MAX;
    if (count > EXPORTS) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        names[i] = name(c);
        size_t n = (size_t)(names[i].end - names[i].p);
        for (unsigned j = 0; j < i; ++j) {
            if (n == (size_t)(names[j].end - names[j].p) && !memcmp(names[j].p, names[i].p, n)) { return false; }
        }
        unsigned kind = byte(c), index = u32(c);
        if (kind == 0 && index < function_count) {
            if (word(names[i], "_start")) { entry = index; }
            if (word(names[i], "main")) { main = index; }
        } else if (!((kind == 1 && index == 0 && table_declared) || (kind == 2 && index == 0 && memory.declared) ||
                     (kind == 3 && index < global_count))) {
            return false;
        }
    }
    if (entry == UINT32_MAX) { entry = main; }
    return !c->bad;
}

struct validation {
    struct label labels[BLOCKS];
    uint8_t values[STACK];
    unsigned height, depth;
};

static bool pop_type(struct validation *v, unsigned expected, uint8_t *actual)
{
    const struct label *scope = &v->labels[v->depth - 1];
    unsigned found = 0;
    if (v->height > scope->base) {
        found = v->values[--v->height];
    } else if (!scope->dead) {
        return false;
    }
    if (actual) { *actual = (uint8_t)found; }
    return !expected || !found || expected == found;
}

static bool push_type(struct validation *v, unsigned type)
{
    if (v->height == STACK) { return false; }
    v->values[v->height++] = (uint8_t)type;
    return true;
}

static bool finish_scope(struct validation *v, const struct label *scope)
{ return (!scope->result || pop_type(v, scope->result, NULL)) && v->height == scope->base; }

static unsigned branch_result(const struct label *label) { return label->kind == W_LOOP ? 0 : label->result; }

struct memop {
    uint8_t bytes, type;
    bool sign;
};

static struct memop memory_op(unsigned op)
{
    static const struct memop operations[] = {
        {4, I32, false}, {8, I64, false}, {4, F32, false}, {8, F64, false}, {1, I32, true},  {1, I32, false},
        {2, I32, true},  {2, I32, false}, {1, I64, true},  {1, I64, false}, {2, I64, true},  {2, I64, false},
        {4, I64, true},  {4, I64, false}, {4, I32, false}, {8, I64, false}, {4, F32, false}, {8, F64, false},
        {1, I32, false}, {2, I32, false}, {1, I64, false}, {2, I64, false}, {4, I64, false}};
    return op >= 0x28 && op <= 0x3e ? operations[op - 0x28] : (struct memop){0};
}

static bool validate(struct cursor *c, struct function *f)
{
    const struct type *signature = &types[f->type];
    unsigned pairs = u32(c), locals = signature->parameters;
    uint8_t local[LOCALS];
    memcpy(local, signature->param, locals);
    if (pairs > LOCALS) { return false; }
    for (unsigned i = 0; i < pairs; ++i) {
        unsigned n = u32(c), type = byte(c);
        if (n > LOCALS - locals || !is_value(type)) { return false; }
        memset(local + locals, type, n);
        locals += n;
    }
    f->locals = locals;
    f->first = code_count;
    struct validation v = {.labels = {{.at = UINT32_MAX, .result = signature->result}}, .depth = 1};
    while (!c->bad && c->p < c->end && v.depth) {
        if (code_count == INSTRUCTIONS) { return false; }
        unsigned at = code_count++, op = byte(c);
        struct code *out = &program[at];
        struct label *scope = &v.labels[v.depth - 1];
        *out = (struct code){.op = (uint8_t)op};
        if (op == W_BLOCK || op == W_LOOP || op == W_IF) {
            unsigned type = byte(c);
            if (v.depth == BLOCKS || (type != EMPTY && !is_value(type)) || (op == W_IF && !pop_type(&v, I32, NULL))) {
                return false;
            }
            out->arity = (uint8_t)(type != EMPTY);
            v.labels[v.depth++] = (struct label){
                .base = v.height, .at = at, .kind = (uint8_t)op, .result = (uint8_t)(type == EMPTY ? 0 : type)};
            continue;
        }
        if (op == W_ELSE) {
            if (scope->kind != W_IF || scope->has_else || !finish_scope(&v, scope)) { return false; }
            program[scope->at].a = at;
            scope->has_else = true;
            scope->dead = false;
            continue;
        }
        if (op == W_END) {
            if (!finish_scope(&v, scope) || (scope->kind == W_IF && !scope->has_else && scope->result)) {
                return false;
            }
            if (scope->at != UINT32_MAX) {
                struct code *opening = &program[scope->at];
                if (scope->has_else) {
                    program[opening->a].a = at;
                } else {
                    opening->a = at;
                }
                opening->b = at;
            }
            --v.depth;
            if (v.depth && scope->result && !push_type(&v, scope->result)) { return false; }
            continue;
        }
        if (op == W_BR || op == W_BR_IF || op == W_RETURN) {
            unsigned idx = op == W_RETURN ? v.depth - 1 : u32(c);
            if (idx >= v.depth || (op == W_BR_IF && !pop_type(&v, I32, NULL))) { return false; }
            unsigned result = branch_result(&v.labels[v.depth - idx - 1]);
            if (result && !pop_type(&v, result, NULL)) { return false; }
            out->a = idx;
            if (op == W_BR_IF) {
                if (result && !push_type(&v, result)) { return false; }
            } else {
                scope->dead = true;
                v.height = scope->base;
            }
            continue;
        }
        if (op == W_BR_TABLE) {
            unsigned n = u32(c);
            if (n >= BRANCHES - branch_count || !pop_type(&v, I32, NULL)) { return false; }
            out->a = branch_count;
            out->b = n;
            unsigned type = 0;
            for (unsigned i = 0; i <= n; ++i) {
                unsigned to = u32(c);
                if (to >= v.depth) { return false; }
                unsigned result = branch_result(&v.labels[v.depth - to - 1]);
                if (i && result != type) { return false; }
                type = result;
                branches[branch_count++] = (uint16_t)to;
            }
            if (type && !pop_type(&v, type, NULL)) { return false; }
            scope->dead = true;
            v.height = scope->base;
            continue;
        }
        unsigned input = 0, output = 0;
        switch (op) {
            case W_UNREACHABLE:
                scope->dead = true;
                v.height = scope->base;
                break;
            case W_NOP: break;
            case W_CALL:
            case W_INDIRECT: {
                out->a = u32(c);
                unsigned index;
                if (op == W_INDIRECT) {
                    if (out->a >= type_count || !table_declared || byte(c) || !pop_type(&v, I32, NULL)) {
                        return false;
                    }
                    index = out->a;
                } else {
                    if (out->a >= function_count) { return false; }
                    index = funcs[out->a].type;
                }
                const struct type *type = &types[index];
                for (unsigned p = type->parameters; p; --p) {
                    if (!pop_type(&v, type->param[p - 1], NULL)) { return false; }
                }
                output = type->result;
                break;
            }
            case W_DROP:
                if (!pop_type(&v, 0, NULL)) { return false; }
                break;
            case W_SELECT: {
                uint8_t right, left;
                if (!pop_type(&v, I32, NULL) || !pop_type(&v, 0, &right) || !pop_type(&v, right, &left) ||
                    !push_type(&v, right ? right : left)) {
                    return false;
                }
                break;
            }
            case W_LOCAL_GET:
            case W_LOCAL_SET:
            case W_LOCAL_TEE:
                out->a = u32(c);
                if (out->a >= locals) { return false; }
                if (op != W_LOCAL_GET) { input = local[out->a]; }
                if (op != W_LOCAL_SET) { output = local[out->a]; }
                break;
            case W_GLOBAL_GET:
            case W_GLOBAL_SET:
                out->a = u32(c);
                if (out->a >= global_count || (op == W_GLOBAL_SET && !global_mut[out->a])) { return false; }
                if (op == W_GLOBAL_GET) {
                    output = global_type[out->a];
                } else {
                    input = global_type[out->a];
                }
                break;
            case W_SIZE:
            case W_GROW:
                if (!memory.declared || byte(c)) { return false; }
                if (op == W_GROW) { input = I32; }
                output = I32;
                break;
            case W_CONST:
            case W_I64_CONST:
            case W_F32_CONST:
            case W_F64_CONST: {
                uint64_t bits = constant(c, op);
                out->a = (uint32_t)bits;
                out->b = (uint32_t)(bits >> 32);
                output = I32 + W_CONST - op;
                break;
            }
            default: {
                struct memop memory_instruction = memory_op(op);
                if (memory_instruction.bytes) {
                    unsigned align = u32(c);
                    out->a = u32(c);
                    if (!memory.declared || align >= 4 || (1u << align) > memory_instruction.bytes) { return false; }
                    input = I32;
                    if (op >= 0x36) {
                        if (!pop_type(&v, memory_instruction.type, NULL)) { return false; }
                    } else {
                        output = memory_instruction.type;
                    }
                } else {
                    struct wasm_numeric numeric = wasm_numeric_type(op);
                    if (!numeric.count || (numeric.count == 2 && !pop_type(&v, numeric.input, NULL))) { return false; }
                    input = numeric.input;
                    output = numeric.result;
                }
                break;
            }
        }
        if ((input && !pop_type(&v, input, NULL)) || (output && !push_type(&v, output))) { return false; }
    }
    f->end = code_count;
    return !v.depth && !c->bad && c->p == c->end;
}

static bool read_code(struct cursor *c)
{
    unsigned n = u32(c);
    if (n != function_count - import_count) { return false; }
    for (unsigned i = import_count; i < function_count; ++i) {
        unsigned size = u32(c);
        struct cursor body = take(c, size);
        if (!validate(&body, &funcs[i])) { return false; }
    }
    return !c->bad;
}

static bool read_data(struct cursor *c)
{
    unsigned count = u32(c);
    if (count > 128) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        uint64_t at;
        if (!memory.declared || u32(c) || !const_expr(c, I32, &at)) { return false; }
        unsigned size = u32(c);
        struct cursor data = take(c, size);
        if (data.bad) { return false; }
        if (!within(at, size)) {
            instantiate_error = true;
        } else if (size) {
            memcpy(memory.data + at, data.p, size);
        }
    }
    return !c->bad;
}

static bool read_elements(struct cursor *c)
{
    unsigned count = u32(c);
    if (count > 128) { return false; }
    for (unsigned i = 0; i < count; ++i) {
        uint64_t at;
        if (!table_declared || u32(c) || !const_expr(c, I32, &at)) { return false; }
        unsigned n = u32(c);
        if (n > (size_t)(c->end - c->p)) { return false; }
        bool fits = at <= table_size && n <= table_size - at;
        if (!fits) { instantiate_error = true; }
        for (unsigned j = 0; j < n; ++j) {
            unsigned fn = u32(c);
            if (fn >= function_count) { return false; }
            if (fits) { table[at + j] = (uint16_t)(fn + 1); }
        }
    }
    return !c->bad;
}

static bool parse(size_t bytes)
{
    if (bytes < 8 || memcmp(module, "\0asm\1\0\0\0", 8)) { return false; }
    struct cursor parser = {module + 8, module + bytes, false};
    unsigned last = 0;
    bool code_seen = false;
    while (parser.p < parser.end && !parser.bad) {
        unsigned id = byte(&parser), size = u32(&parser);
        struct cursor section = take(&parser, size);
        if (section.bad) { return false; }
        if (!id) {
            (void)name(&section);
            if (section.bad) { return false; }
            continue;
        }
        if (id <= last || id > 11) { return false; }
        last = id;
        bool ok;
        switch (id) {
            case 1: ok = read_types(&section); break;
            case 2: ok = read_imports(&section); break;
            case 3: ok = read_functions(&section); break;
            case 4: ok = read_table(&section); break;
            case 5: ok = read_memory(&section); break;
            case 6: ok = read_globals(&section); break;
            case 7: ok = read_exports(&section); break;
            case 8:
                start = u32(&section);
                ok = start < function_count && !types[funcs[start].type].parameters && !types[funcs[start].type].result;
                break;
            case 9: ok = read_elements(&section); break;
            case 10:
                code_seen = true;
                ok = read_code(&section);
                break;
            case 11: ok = read_data(&section); break;
            default: return false;
        }
        if (!ok || section.bad || section.p != section.end) { return false; }
    }
    return !parser.bad && (code_seen || function_count == import_count);
}
static bool wasm_io(unsigned which, const uint64_t *args, uint64_t *result)
{
    uint32_t fd = args[0], iov = args[1], count = args[2], written = args[3];
    bool reading = which == IMPORT_READ;
    if (count > 64 || !within(iov, (uint64_t)count * 8) || !within(written, 4)) {
        *result = 21;
        return true;
    }
    uint32_t offset[64], length[64];
    uint64_t total = 0;
    for (unsigned i = 0; i < count; ++i) {
        offset[i] = (uint32_t)obj_get(memory.data + iov + i * 8, 4);
        length[i] = (uint32_t)obj_get(memory.data + iov + i * 8 + 4, 4);
        if (!within(offset[i], length[i])) {
            *result = 21;
            return true;
        }
        total += length[i];
    }
    if (total > 1024 * 1024) {
        *result = 28;
        return true;
    }
    if (fd > 3 || closed[fd] || (fd == 3 ? !allowed_peer.port : (reading ? fd != 0 : fd < 1))) {
        *result = 8;
        return true;
    }
    if (fd == 3 && tcp_socket < 0 && total) {
        tcp_deadline = uos_time_ms() + 10000;
        tcp_socket = uos_tcp_open(&allowed_peer);
        if (tcp_socket < 0 || tcp_wait_connected((uint64_t)tcp_socket, tcp_deadline)) {
            if (tcp_socket >= 0) {
                (void)uos_tcp_close((uint64_t)tcp_socket);
                tcp_socket = -1;
            }
            closed[3] = true;
            *result = 29;
            return true;
        }
    }
    unsigned moved = 0;
    for (unsigned i = 0; i < count; ++i) {
        unsigned at = 0;
        while (at < length[i]) {
            unsigned size = length[i] - at;
            if (size > 512) { size = 512; }
            void *buffer = memory.data + offset[i] + at;
            int64_t n;
            if (fd == 3) {
                n = reading ? tcp_read_until((uint64_t)tcp_socket, buffer, size, tcp_deadline)
                            : tcp_write_until((uint64_t)tcp_socket, buffer, size, tcp_deadline);
            } else if (reading) {
                n = files[0] >= 0   ? uos_read((uint64_t)files[0], buffer, size)
                    : stdin_allowed ? uos_stdin(buffer, size)
                                    : 0;
            } else if (fd == 1 && files[1] >= 0) {
                n = uos_write_file((uint64_t)files[1], buffer, size);
            } else {
                n = fd == 1 ? uos_write(buffer, size) : uos_nfd_write(2, buffer, size);
            }
            if (n < 0 || (uint64_t)n > size) {
                dev_le(memory.data + written, moved, 4);
                *result = 29;
                return true;
            }
            moved += (unsigned)n;
            at += (unsigned)n;
            if ((uint64_t)n < size) {
                dev_le(memory.data + written, moved, 4);
                *result = 0;
                return true;
            }
        }
    }
    dev_le(memory.data + written, moved, 4);
    *result = 0;
    return true;
}

static bool host(unsigned which, const uint64_t *args, uint64_t *out)
{
    if (which > WASI_BASE) {
        return wasi_call(
            which - WASI_BASE, args, out, memory.data, memory.declared ? (uint64_t)memory.pages * WASM_PAGE : 0,
            &terminated, &exit_code);
    }
    if (which == IMPORT_WRITE || which == IMPORT_READ) { return wasm_io(which, args, out); }
    if (which == IMPORT_EXIT) {
        exit_code = args[0] & 255;
        terminated = true;
        return true;
    }
    if (which == IMPORT_CLOSE) {
        uint32_t fd = args[0];
        if (fd > 3 || closed[fd] || (fd == 3 && !allowed_peer.port)) {
            *out = 8;
        } else {
            closed[fd] = true;
            *out = 0;
            if (fd < 2 && files[fd] >= 0) {
                *out = uos_close((uint64_t)files[fd]) ? 29 : 0;
                files[fd] = -1;
            }
            if (fd == 3 && tcp_socket >= 0) {
                *out = uos_tcp_close((uint64_t)tcp_socket) ? 29 : 0;
                tcp_socket = -1;
            }
        }
    } else if (which == IMPORT_ARGS) {
        *out = 0;
    } else if (which == IMPORT_ARGSIZE) {
        if (!within(args[0], 4) || !within(args[1], 4)) {
            *out = 21;
        } else {
            dev_le(memory.data + args[0], 0, 4);
            dev_le(memory.data + args[1], 0, 4);
            *out = 0;
        }
    } else if (which == IMPORT_CLOCK) {
        if (!clock_allowed) {
            *out = 76;
        } else if (args[0] != 1) {
            *out = 28;
        } else if (!within(args[2], 8)) {
            *out = 21;
        } else {
            int64_t us = uos_time_us();
            if (us < 0 || (uint64_t)us > UINT64_MAX / 1000) {
                *out = 29;
            } else {
                dev_le(memory.data + args[2], (uint64_t)us * 1000, 8);
                *out = 0;
            }
        }
    } else {
        return false;
    }
    return true;
}

enum { FRAMES = 32 };
struct control {
    unsigned begin, end, height, arity;
    bool loop;
};
static struct {
    uint64_t locals[LOCALS], values[STACK];
    struct control labels[BLOCKS];
} frame[FRAMES];

static bool execute(unsigned fn, const uint64_t *args, uint64_t *out, unsigned depth)
{
    if (depth == FRAMES) { return false; }
    const struct function *function = &funcs[fn];
    if (function->import) { return host(function->import, args, out); }
    if (native[fn]) {
        unsigned cost = function->end - function->first;
        if (fuel < cost) { return false; }
        fuel -= cost;
        ++native_calls;
        *out = native[fn](args);
        return true;
    }
    ++interpreted_calls;
    uint64_t *local = frame[depth].locals, *values = frame[depth].values;
    struct control *labels = frame[depth].labels;
    memset(local, 0, function->locals * sizeof(*local));
    unsigned params = types[function->type].parameters;
    if (params) { memcpy(local, args, params * sizeof(*local)); }
    unsigned n = 0, level = 1, pc = function->first;
    labels[0] = (struct control){pc, function->end - 1, 0, types[function->type].result != 0, false};
    while (!terminated && pc < function->end && level) {
        if (!fuel) { return false; }
        --fuel;
        const struct code *in = &program[pc++];
        unsigned op = in->op;
        uint64_t value = 0;
        if (op == W_BLOCK || op == W_LOOP || op == W_IF) {
            bool skip = op == W_IF && !values[--n];
            labels[level++] = (struct control){pc, in->b, n, in->arity, op == W_LOOP};
            if (skip) { pc = in->a == in->b ? in->b : in->a + 1; }
        } else if (op == W_ELSE) {
            pc = in->a;
        } else if (op == W_END) {
            --level;
        } else if (op == W_BR || op == W_BR_IF || op == W_RETURN || op == W_BR_TABLE) {
            if (op == W_BR_IF && !values[--n]) { continue; }
            unsigned label = in->a;
            if (op == W_BR_TABLE) {
                unsigned selector = values[--n];
                label = branches[in->a + (selector < in->b ? selector : in->b)];
            }
            unsigned destination = level - 1 - label;
            const struct control *target = &labels[destination];
            unsigned arity = target->loop ? 0 : target->arity;
            if (arity) { value = values[n - 1]; }
            n = target->height;
            if (arity) { values[n++] = value; }
            pc = target->loop ? target->begin : target->end;
            level = destination + 1;
        } else if (op >= W_CONST && op <= W_F64_CONST) {
            values[n++] = in->a | ((uint64_t)in->b << 32);
        } else if (op == W_LOCAL_GET) {
            values[n++] = local[in->a];
        } else if (op == W_LOCAL_SET) {
            local[in->a] = values[--n];
        } else if (op == W_LOCAL_TEE) {
            local[in->a] = values[n - 1];
        } else if (op == W_GLOBAL_GET) {
            values[n++] = globals[in->a];
        } else if (op == W_GLOBAL_SET) {
            globals[in->a] = values[--n];
        } else if (op == W_DROP) {
            --n;
        } else if (op == W_SELECT) {
            value = values[n - 1] ? values[n - 3] : values[n - 2];
            n -= 2;
            values[n - 1] = value;
        } else if (op == W_CALL || op == W_INDIRECT) {
            unsigned callee = in->a;
            if (op == W_INDIRECT) {
                unsigned slot = values[--n];
                if (slot >= table_size || !table[slot]) { return false; }
                callee = table[slot] - 1;
                const struct type *actual = &types[funcs[callee].type], *expected = &types[in->a];
                if (actual->parameters != expected->parameters || actual->result != expected->result ||
                    memcmp(actual->param, expected->param, actual->parameters)) {
                    return false;
                }
            }
            const struct type *type = &types[funcs[callee].type];
            n -= type->parameters;
            if (!execute(callee, values + n, &value, depth + 1)) { return false; }
            if (type->result) { values[n++] = value; }
        } else if (op == W_SIZE) {
            values[n++] = memory.pages;
        } else if (op == W_GROW) {
            unsigned pages = values[n - 1];
            values[n - 1] = UINT32_MAX;
            if (pages <= memory.max - memory.pages) {
                values[n - 1] = memory.pages;
                memory.pages += pages;
            }
        } else if (op == W_UNREACHABLE) {
            return false;
        } else if (op != W_NOP) {
            struct memop memory_instruction = memory_op(op);
            unsigned unit = memory_instruction.bytes;
            if (unit) {
                bool store = op >= 0x36;
                if (store) { value = values[--n]; }
                uint64_t address = (uint64_t)values[--n] + in->a;
                if (address > UINT32_MAX || !within((uint32_t)address, unit)) { return false; }
                if (store) {
                    dev_le(memory.data + address, value, unit);
                } else {
                    value = obj_get(memory.data + address, unit);
                    if (memory_instruction.sign) {
                        unsigned bits = unit * 8;
                        if (value & (UINT64_C(1) << (bits - 1))) { value |= UINT64_MAX << bits; }
                        if (memory_instruction.type == I32) { value = (uint32_t)value; }
                    }
                    values[n++] = value;
                }
            } else {
                struct wasm_numeric numeric = wasm_numeric_type(op);
                if (!numeric.count) { return false; }
                uint64_t b = values[--n], a = numeric.count == 2 ? values[--n] : 0;
                if (!wasm_numeric_exec(op, a, b, &value)) { return false; }
                values[n++] = value;
            }
        }
    }
    if (!terminated && types[function->type].result) { *out = values[0]; }
    return true;
}

static bool tcp_peer(unsigned arg, struct uos_tcp_peer *peer)
{
    char address[16], port[6];
    if (uos_arg(arg, address, sizeof(address)) <= 0 || uos_arg(arg + 1, port, sizeof(port)) <= 0) { return false; }
    const char *p = address;
    for (unsigned i = 0; i < 4; ++i) {
        unsigned value = 0, digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 3) {
            value = value * 10 + (unsigned)(*p++ - '0');
            ++digits;
        }
        if (!digits || value > 255 || *p != (i == 3 ? 0 : '.')) { return false; }
        peer->ipv4[i] = (uint8_t)value;
        if (i < 3) { ++p; }
    }
    unsigned number;
    if (!app_args_uint(port, 65535, &number) || !number) { return false; }
    peer->port = (uint16_t)number;
    return true;
}

/* uwasm --wasi [--dir GUEST:HOST]... [--env NAME=VALUE]... MODULE [ARG]... */
static char wasi_strings[WASI_MAX_ARGS + WASI_MAX_ENV + 2 * WASI_MAX_PREOPENS][DEV_PATH];
static int run_wasi(unsigned argc)
{
    struct wasi_options o = {0};
    unsigned used = 0, arg = 2;
    const char *path = NULL;
    for (; arg < argc; ++arg) {
        char *text = wasi_strings[used];
        if (used == sizeof(wasi_strings) / sizeof(wasi_strings[0]) || uos_arg(arg, text, DEV_PATH) <= 0) { return 2; }
        ++used;
        if (!path && (!strcmp(text, "--dir") || !strcmp(text, "--env")) && arg + 1 < argc) {
            bool dir = !strcmp(text, "--dir");
            char *value = wasi_strings[used];
            if (used == sizeof(wasi_strings) / sizeof(wasi_strings[0]) || uos_arg(++arg, value, DEV_PATH) <= 0) {
                return 2;
            }
            ++used;
            char *colon = strchr(value, ':');
            if (dir) {
                if (!colon || o.preopens == WASI_MAX_PREOPENS) { return 2; }
                *colon = 0;
                o.guest[o.preopens] = value;
                o.host[o.preopens++] = colon + 1;
            } else {
                if (!strchr(value, '=') || o.envc == WASI_MAX_ENV) { return 2; }
                o.env[o.envc++] = value;
            }
            continue;
        }
        if (!path) { path = text; }
        if (o.argc == WASI_MAX_ARGS) { return 2; }
        o.argv[o.argc++] = text;
    }
    if (!path) {
        uos_puts("Usage: uwasm --wasi [--dir GUEST:HOST]... [--env NAME=VALUE]... MODULE [ARG]...\n");
        return 2;
    }
    wasi_mode = true;
    fuel = 100000000; /* general programs run longer than the legacy fixtures; still bounded */
    size_t bytes;
    if (!dev_read(path, module, sizeof(module), &bytes) || !parse(bytes)) {
        uos_puts("uwasm: invalid or unsupported WASI module\n");
        return 1;
    }
    if (instantiate_error || entry == UINT32_MAX || types[funcs[entry].type].parameters) {
        uos_puts("uwasm: no _start entry point\n");
        return 1;
    }
    if (!wasi_setup(&o)) {
        uos_puts("uwasm: a preopened directory is missing\n");
        return 1;
    }
    uint64_t value = 0;
    bool ok = start == UINT32_MAX || execute(start, NULL, &value, 0);
    if (ok && !terminated && entry != start) { ok = execute(entry, NULL, &value, 0); }
    wasi_close_all();
    if (!ok) {
        uos_puts("uwasm: execution trap or resource limit\n");
        return 1;
    }
    return terminated ? (int)exit_code : 0;
}

int app_main(void)
{
    unsigned argc = uos_argc();
    char input[DEV_PATH];
    unsigned arg = 1;
    if (argc >= 2 && uos_arg(1, input, sizeof(input)) > 0 && !strcmp(input, "--wasi")) { return run_wasi(argc); }
    if (argc < 2 || argc > 7 || uos_arg(arg, input, sizeof(input)) <= 0) {
        uos_puts(
            "Usage: uwasm [--jit|--profile|--clock|--tcp IP PORT] MODULE [INPUT-FILE|- [NEW-OUTPUT-FILE]] | uwasm -v MODULE\n");
        return 2;
    }
    bool verify = !strcmp(input, "-v");
    bool jit = !strcmp(input, "--jit"), profile = jit || !strcmp(input, "--profile");
    clock_allowed = !strcmp(input, "--clock");
    bool tcp = !strcmp(input, "--tcp");
    if (tcp) {
        if (argc < 5 || !tcp_peer(arg + 1, &allowed_peer)) { return 2; }
        arg += 3;
        if (uos_arg(arg, input, sizeof(input)) <= 0) { return 2; }
    }
    if (verify && argc != 3) { return 2; }
    if ((verify || profile || clock_allowed) && uos_arg(++arg, input, sizeof(input)) <= 0) { return 2; }
    if (argc > arg + 3) { return 2; }
    size_t bytes;
    if (!dev_read(input, module, sizeof(module), &bytes) || !parse(bytes)) {
        uos_puts("uwasm: invalid or unsupported module\n");
        return 1;
    }
    if (verify) {
        uos_puts("uwasm: valid WebAssembly module\n");
        return 0;
    }
    if (instantiate_error) {
        uos_puts("uwasm: active segment exceeds initial memory or table\n");
        return 1;
    }
    if ((entry == UINT32_MAX && start == UINT32_MAX) || (entry != UINT32_MAX && types[funcs[entry].type].parameters)) {
        uos_puts("uwasm: no zero-argument entry point\n");
        return 1;
    }
    if (argc > arg + 1) {
        if (uos_arg(arg + 1, input, sizeof(input)) <= 0 ||
            (strcmp(input, "-") && (files[0] = uos_open(input, UOS_READ)) < 0)) {
            uos_puts("uwasm: cannot open input file\n");
            return 1;
        }
        stdin_allowed = !strcmp(input, "-");
    }
    if (argc > arg + 2 &&
        (uos_arg(arg + 2, input, sizeof(input)) <= 0 || !dev_data_path(input) ||
         (files[1] = uos_open(input, UOS_WRITE | UOS_CREATE | UOS_EXCL)) < 0)) {
        uos_puts("uwasm: cannot create output file\n");
        return 1;
    }
    if (jit) { prepare_jit(); }
    uint64_t before = profile ? uos_time_us() : 0;
    uint64_t value = 0;
    bool ok = start == UINT32_MAX || execute(start, NULL, &value, 0);
    if (ok && !terminated && entry != UINT32_MAX && entry != start) { ok = execute(entry, NULL, &value, 0); }
    if (profile) {
        profile_counter("uwasm: elapsed_us=", uos_time_us() - before);
        profile_counter(" native_calls=", native_calls);
        profile_counter(" interpreted_calls=", interpreted_calls);
        uos_puts("\n");
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (files[i] >= 0 && uos_close((uint64_t)files[i])) { ok = false; }
    }
    if (tcp_socket >= 0 && uos_tcp_close((uint64_t)tcp_socket)) { ok = false; }
    if (!ok) {
        uos_puts("uwasm: execution trap or resource limit\n");
        return 1;
    }
    if (terminated) { return (int)exit_code; }
    return entry != UINT32_MAX && types[funcs[entry].type].result == I32 ? (int)(value & 255) : 0;
}
