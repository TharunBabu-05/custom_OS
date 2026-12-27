
#include "native_object.h"
#include "dwarf_line.h"
#include "dwarf.h"

enum { BREAK_WORD = 0xd4200000U, BREAKS = 8 };
struct breakpoint {
    uint64_t at;
    uint32_t instruction;
};
static struct breakpoint breaks[BREAKS];
static unsigned char map[16 + NATIVE_SECTION_MAX / 2];
static size_t map_bytes;
static char *source;
static uint64_t pid;
static struct blob symbols;
static struct dwarf debug; /* task 605: DWARF from the program's own ELF */
static bool have_debug;

static int64_t call(unsigned op, uint64_t arg, uint64_t value) { return uos_ptrace(op, pid, arg, value); }

static unsigned line_for(uint64_t pc)
{
    uint64_t base = obj_get(map + 8, 8);
    if (map_bytes < 16 || pc < base || (pc - base) % 4 || (pc - base) / 4 >= (map_bytes - 16) / 2) { return 0; }
    return (unsigned)obj_get(map + 16 + (pc - base) / 2, 2);
}

static void show_source(unsigned line)
{
    if (!source || !line) { return; }
    const char *text = source;
    for (unsigned i = 1; i < line; ++i) {
        text = strchr(text, '\n');
        if (!text) { return; }
        ++text;
    }
    size_t n = strcspn(text, "\r\n");
    printf("%u  %.*s\n", line, (int)(n > 200 ? 200 : n), text);
}

static bool regs(struct uos_debug_regs *r)
{
    if (!call(UOS_PTRACE_GETREGS, (uintptr_t)r, 0)) { return true; }
    uos_puts("udbg: process is not stopped\n");
    return false;
}

static void report(const struct uos_debug_regs *r)
{
    printf(
        "%s pc=0x%llx sp=0x%llx x0=0x%llx\n",
        r->reason == UOS_DEBUG_STEP        ? "step"
            : r->reason == UOS_DEBUG_BREAK ? "breakpoint"
            : r->reason == UOS_DEBUG_WATCH ? "watchpoint"
                                           : "entry",
        (unsigned long long)r->pc, (unsigned long long)r->sp, (unsigned long long)r->x[0]);
    show_source(line_for(r->pc));
    struct dwarf_line where;
    struct dwarf_function function;
    if (have_debug && dwarf_line_at(&debug, r->pc, &where)) {
        const char *base = strrchr(where.file, '/');
        printf(
            "  in %s at %s:%u\n", dwarf_function_at(&debug, r->pc, &function) ? function.name : "?",
            base ? base + 1 : where.file, where.line);
    }
}

static struct breakpoint *find_break(uint64_t at)
{
    for (unsigned i = 0; i < BREAKS; ++i) {
        if (breaks[i].at == at) { return &breaks[i]; }
    }
    return NULL;
}

static bool breakpoint(uint64_t at, bool remove)
{
    struct breakpoint *b = find_break(at);
    if (remove) {
        if (!b || call(UOS_PTRACE_POKETEXT, b->at, b->instruction)) { return false; }
        *b = (struct breakpoint){0};
        return true;
    }
    if (b) { return false; }
    b = find_break(0);
    int64_t original = call(UOS_PTRACE_PEEKTEXT, at, 0);
    if (!at || !b || original < 0 || call(UOS_PTRACE_POKETEXT, at, BREAK_WORD)) { return false; }
    *b = (struct breakpoint){at, (uint32_t)original};
    return true;
}

static int64_t wait_stop(void)
{
    unsigned attempts = 0;
    while (attempts++ < 3500) {
        int64_t status = call(UOS_PTRACE_STATUS, 0, 0);
        if (status) { return status; }
        (void)uos_sleep_ms(20);
    }
    return UOS_ETIMEDOUT;
}

static int64_t advance(unsigned op, uint64_t pc)
{
    struct breakpoint *b = find_break(pc);
    if (b) {
        if (call(UOS_PTRACE_POKETEXT, b->at, b->instruction) || call(UOS_PTRACE_STEP, 0, 0)) { return UOS_ERROR; }
        int64_t status = wait_stop();
        if (status <= 0) { return status; }
        if (call(UOS_PTRACE_POKETEXT, b->at, BREAK_WORD)) { return UOS_ERROR; }
        if (op == UOS_PTRACE_STEP || status != UOS_DEBUG_STEP) { return status; }
    }
    return call(op, 0, 0) ? UOS_ERROR : wait_stop();
}

static uint64_t source_address(unsigned wanted)
{
    for (size_t i = 16; i + 1 < map_bytes; i += 2) {
        if (obj_get(map + i, 2) == wanted) { return obj_get(map + 8, 8) + (i - 16) * 2; }
    }
    return 0;
}

static void instructions(uint64_t at)
{
    for (unsigned i = 0; i < 8; ++i, at += 4) {
        int64_t word = call(UOS_PTRACE_PEEKTEXT, at, 0);
        if (word < 0) { break; }
        const char *mnemonic = "word";
        if ((word & 0xffe0001f) == BREAK_WORD) {
            mnemonic = "brk";
        } else if ((word & 0xffe0001f) == 0xd4000001U) {
            mnemonic = "svc";
        } else if ((word & 0xfffffc1f) == 0xd65f0000U) {
            mnemonic = "ret";
        } else if (word == 0xd503201fU) {
            mnemonic = "nop";
        } else if ((word & 0xfc000000) == 0x94000000U) {
            mnemonic = "bl";
        } else if ((word & 0xfc000000) == 0x14000000U) {
            mnemonic = "b";
        } else if ((word & 0x7f800000) == 0x52800000U) {
            mnemonic = "movz";
        } else if ((word & 0x7f000000) == 0x11000000U) {
            mnemonic = "add";
        }
        printf("0x%llx  %08x  %s\n", (unsigned long long)at, (unsigned)word, mnemonic);
    }
}

/* ---- Source-level debugging from DWARF (task 605) ---- */

static bool peek(uint64_t address, uint64_t *value) { return !call(UOS_PTRACE_PEEKDATA, address, (uintptr_t)value); }

/* size bytes at any alignment, little-endian, from aligned words. */
static bool read_bytes(uint64_t address, unsigned size, uint64_t *out)
{
    uint64_t base = address & ~7ull, low, high = 0;
    unsigned shift = (unsigned)(address & 7);
    if (size > 8 || !peek(base, &low) || (shift + size > 8 && !peek(base + 8, &high))) { return false; }
    uint64_t value = shift ? low >> (8 * shift) | high << (64 - 8 * shift) : low;
    *out = size == 8 ? value : value & ((1ull << (8 * size)) - 1);
    return true;
}

static void registers(const struct uos_debug_regs *r, uint64_t reg[32])
{
    for (unsigned i = 0; i < 31; ++i) { reg[i] = r->x[i]; }
    reg[31] = r->sp;
}

/* The frame base of the function at pc, with registers reg. */
static bool frame_base(const struct dwarf_function *f, uint64_t pc, const uint64_t reg[32], uint64_t *base)
{
    if (!f->cfa_base) {
        if (f->base_register > 31) { return false; }
        *base = reg[f->base_register] + (uint64_t)f->base_offset;
        return true;
    }
    struct dwarf_frame frame;
    if (!dwarf_frame_at(&debug, pc, &frame)) { return false; }
    *base = reg[frame.cfa_register] + (uint64_t)frame.cfa_offset;
    return true;
}

static void format_value(uint64_t address, uint64_t type_offset, unsigned depth)
{
    struct dwarf_type type;
    uint64_t value;
    if (!dwarf_type(&debug, type_offset, &type)) {
        uos_puts("<no type>");
        return;
    }
    if (type.kind == 's') {
        struct dwarf_member members[8];
        unsigned count = depth ? 0 : dwarf_members(&debug, type.offset, members, 8);
        uos_puts("{");
        for (unsigned i = 0; i < count; ++i) {
            printf("%s%s = ", i ? ", " : "", members[i].name ? members[i].name : "?");
            format_value(address + members[i].offset, members[i].type, depth + 1);
        }
        uos_puts(count ? "}" : "...}");
        return;
    }
    if (type.kind == 'a' || type.kind == 'f' || type.kind == '?' || !type.size || type.size > 8) {
        printf("<%s at 0x%llx>", type.name ? type.name : "value", (unsigned long long)address);
        return;
    }
    if (!read_bytes(address, type.size, &value)) {
        printf("<unreadable 0x%llx>", (unsigned long long)address);
        return;
    }
    if (type.kind == 'i') {
        int64_t signed_value =
            type.size == 8 ? (int64_t)value : (int64_t)(value << (64 - 8 * type.size)) >> (64 - 8 * type.size);
        printf("%lld", (long long)signed_value);
    } else if (type.kind == 'c') {
        printf("%llu", (unsigned long long)value);
        if (value >= 32 && value < 127) { printf(" '%c'", (char)value); }
    } else if (type.kind == 'p') {
        printf("0x%llx", (unsigned long long)value);
    } else {
        printf("%llu", (unsigned long long)value);
    }
}

/* A local's or a global's address: locals of the function at the stop, then
 * the ELF symbol table. *type is 0 for a global (printed by symbol size). */
static bool resolve(const struct uos_debug_regs *r, const char *name, uint64_t *address, uint64_t *type, uint64_t *size)
{
    struct dwarf_function f;
    uint64_t reg[32], base;
    registers(r, reg);
    if (have_debug && dwarf_function_at(&debug, r->pc, &f) && frame_base(&f, r->pc, reg, &base)) {
        for (unsigned i = 0; i < f.count; ++i) {
            if (f.variables[i].located && !strcmp(f.variables[i].name, name)) {
                *address = base + (uint64_t)f.variables[i].offset;
                *type = f.variables[i].type;
                *size = 0;
                return true;
            }
        }
    }
    *type = 0;
    *address = have_debug ? dwarf_symbol(&debug, name, size) : 0;
    return *address != 0;
}

static void print_named(const struct uos_debug_regs *r, const char *name)
{
    uint64_t address, type, size, value;
    if (!resolve(r, name, &address, &type, &size)) {
        printf("udbg: no variable %s here\n", name);
        return;
    }
    printf("%s = ", name);
    if (type) {
        format_value(address, type, 0);
    } else if (size && size <= 8 && read_bytes(address, (unsigned)size, &value)) {
        printf(
            "%lld", (long long)(size == 8 ? (int64_t)value : (int64_t)(value << (64 - 8 * size)) >> (64 - 8 * size)));
    } else {
        printf("<global at 0x%llx>", (unsigned long long)address);
    }
    uos_puts("\n");
}

static void locals(const struct uos_debug_regs *r)
{
    struct dwarf_function f;
    uint64_t reg[32], base;
    registers(r, reg);
    if (!have_debug || !dwarf_function_at(&debug, r->pc, &f) || !frame_base(&f, r->pc, reg, &base)) {
        uos_puts("udbg: no debug information for this location\n");
        return;
    }
    printf("%s:\n", f.name);
    for (unsigned i = 0; i < f.count; ++i) {
        const struct dwarf_variable *v = &f.variables[i];
        if (!v->located) { continue; }
        printf("  %s%s = ", v->parameter ? "(arg) " : "", v->name);
        format_value(base + (uint64_t)v->offset, v->type, 0);
        uos_puts("\n");
    }
}

/* Backtrace by the frame tables: each frame's CFA gives the caller's sp and
 * where its x29 and return address were saved. */
static bool frames_dwarf(const struct uos_debug_regs *r)
{
    uint64_t reg[32], pc = r->pc;
    registers(r, reg);
    struct dwarf_frame frame;
    if (!have_debug || !dwarf_frame_at(&debug, pc, &frame)) { return false; }
    for (unsigned i = 0; i < 16; ++i) {
        struct dwarf_function f;
        struct dwarf_line where;
        printf("#%u 0x%llx %s", i, (unsigned long long)pc, dwarf_function_at(&debug, pc, &f) ? f.name : "??");
        if (dwarf_line_at(&debug, pc, &where)) {
            const char *base = strrchr(where.file, '/');
            printf(" at %s:%u", base ? base + 1 : where.file, where.line);
        }
        uos_puts("\n");
        if (!dwarf_frame_at(&debug, pc, &frame) || frame.cfa_register > 31) { break; }
        uint64_t cfa = reg[frame.cfa_register] + (uint64_t)frame.cfa_offset, ra = reg[30], fp = reg[29];
        const struct dwarf_rule *ra_rule = &frame.rules[30], *fp_rule = &frame.rules[29];
        if ((ra_rule->kind == DWARF_OFFSET && !peek(cfa + (uint64_t)ra_rule->value, &ra)) ||
            (fp_rule->kind == DWARF_OFFSET && !peek(cfa + (uint64_t)fp_rule->value, &fp)) ||
            ra_rule->kind == DWARF_UNDEFINED || ra < 4) {
            break;
        }
        reg[31] = cfa;
        reg[29] = fp;
        reg[30] = 0;
        pc = ra - 4;
        if (!dwarf_function_at(&debug, pc, &f)) { /* left the code with debug information */
            printf("#%u 0x%llx\n", i + 1, (unsigned long long)pc);
            break;
        }
    }
    return true;
}

static void frames(const struct uos_debug_regs *r)
{
    if (frames_dwarf(r)) { return; }
    uint64_t pc = r->pc, frame = r->x[29];
    for (unsigned i = 0; i < 16; ++i) {
        struct symbol match = find_symbol(symbols, pc);
        printf("#%u 0x%llx", i, (unsigned long long)pc);
        if (match.name) { printf(" %s+0x%llx", match.name, (unsigned long long)match.delta); }
        struct dwarf_location location = dwarf_line(symbols, pc);
        if (location.file) { printf(" %s:%u", location.file, (unsigned)location.line); }
        uos_puts("\n");
        if (frame < r->sp || frame & 15 || frame > UINT64_MAX - 16) { break; }
        uint64_t previous, link;
        if (call(UOS_PTRACE_PEEKDATA, frame, (uintptr_t)&previous) ||
            call(UOS_PTRACE_PEEKDATA, frame + 8, (uintptr_t)&link) || link < 4) {
            break;
        }
        pc = link - 4;
        if (previous <= frame) {
            frame = 0;
        } else {
            frame = previous;
        }
    }
}
/* `next` by DWARF lines: single-step until a new line's first instruction
 * in this function, running calls to their return address and stopping if
 * the function returns. */
static int64_t next_line(struct uos_debug_regs *state)
{
    struct dwarf_line start, now;
    struct dwarf_function function;
    if (!dwarf_line_at(&debug, state->pc, &start) || !dwarf_function_at(&debug, state->pc, &function)) {
        return advance(UOS_PTRACE_STEP, state->pc);
    }
    int64_t status = UOS_DEBUG_STEP;
    for (unsigned i = 0; i < 4096; ++i) {
        status = advance(UOS_PTRACE_STEP, state->pc);
        if (status != UOS_DEBUG_STEP || !regs(state)) { return status; }
        bool inside = state->pc >= function.low && state->pc < function.high;
        if (!inside) {
            uint64_t back = state->x[30];
            if (back < function.low || back >= function.high) { return status; } /* returned */
            /* Entered a call: run it to the return address. */
            bool temporary = !find_break(back);
            if (temporary && !breakpoint(back, false)) { return UOS_ERROR; }
            status = advance(UOS_PTRACE_CONT, state->pc);
            if (temporary) { (void)breakpoint(back, true); }
            if (status < 0 || !regs(state) || state->pc != back) { return status; }
            status = UOS_DEBUG_STEP;
        }
        if (dwarf_line_at(&debug, state->pc, &now) && now.line != start.line && state->pc == now.start) {
            return status;
        }
    }
    return status;
}

/* A breakpoint address from ADDRESS, FILE:LINE or FUNCTION. */
static uint64_t break_address(const char *text, bool numeric, uint64_t value)
{
    if (numeric) { return value; }
    const char *colon = strrchr(text, ':');
    if (have_debug && colon && colon[1]) {
        char file[96];
        size_t n = (size_t)(colon - text);
        if (n >= sizeof(file)) { return 0; }
        memcpy(file, text, n);
        file[n] = 0;
        unsigned actual = 0;
        uint64_t at = dwarf_line_address(&debug, file, (unsigned)strtoul(colon + 1, NULL, 10), &actual);
        if (at && actual != strtoul(colon + 1, NULL, 10)) {
            printf("udbg: line %u has no code; using %u\n", (unsigned)strtoul(colon + 1, NULL, 10), actual);
        }
        return at;
    }
    uint64_t size, at = have_debug ? dwarf_symbol(&debug, text, &size) : 0;
    return at && have_debug ? dwarf_after_prologue(&debug, at) : at;
}

static void load_symbols(const char *program)
{
    struct uos_entry entry;
    if (uos_stat(program, &entry) || entry.bytes < 64 || entry.bytes > 8 * 1024 * 1024) { return; }
    unsigned char *data = malloc((size_t)entry.bytes);
    size_t bytes;
    if (data && dev_read(program, data, (size_t)entry.bytes, &bytes) && bytes >= 64 &&
        !memcmp(data, "\177ELF\2\1\1", 7) && le(data + 16, 2) == 2) {
        symbols = (struct blob){data, bytes};
        have_debug = dwarf_open(&debug, data, bytes) && debug.line.data && debug.info.data;
    } else {
        free(data);
    }
}

int app_main(void)
{
    char program[DEV_PATH], path[DEV_PATH], line[128];
    unsigned argc = uos_argc();
    if ((argc != 2 && argc != 4) || uos_arg(1, program, sizeof(program)) <= 0) {
        uos_puts("Usage: udbg PROGRAM [LINE_MAP SOURCE]\n");
        return 2;
    }
    if (argc == 4) {
        size_t n;
        if (uos_arg(2, path, sizeof(path)) <= 0 || !dev_read(path, map, sizeof(map), &map_bytes) || map_bytes < 16 ||
            (map_bytes & 1) || memcmp(map, "UOSLINE\1", 8) || uos_arg(3, path, sizeof(path)) <= 0 ||
            !(source = dev_source(path, DEV_SOURCE_MAX, &n))) {
            uos_puts("udbg: invalid line map or source\n");
            return 1;
        }
    }
    struct app_args args = {0};
    if (!dev_args_add(&args, program)) {
        free(source);
        return 1;
    }
    int64_t child = uos_spawn_ex(&args, 60, NULL, UOS_SPAWN_DEBUG | UOS_SPAWN_INHERIT_STREAMS);
    if (child < 0) {
        printf("udbg: cannot start traced child (%lld)\n", (long long)child);
        free(source);
        return 1;
    }
    load_symbols(program);
    pid = (uint64_t)child;
    struct uos_debug_regs state;
    if (regs(&state)) { report(&state); }
    unsigned result = 0;
    uos_puts(
        "regs | bt | locals | print NAME | watch ADDRESS|NAME | unwatch | dis [ADDRESS] | peek ADDRESS\n"
        "break|delete ADDRESS|FILE:LINE|FUNCTION | line N | step | next | cont | skip | quit\n");
    if (have_debug) { uos_puts("udbg: DWARF line, frame and variable information loaded\n"); }
    for (;;) {
        uos_puts("udbg> ");
        int64_t length = uos_readline(line, sizeof(line));
        if (length < 0 || !strcmp(line, "quit")) { break; }
        char *arg = strchr(line, ' ');
        uint64_t value = 0;
        bool numeric = false;
        if (arg) {
            *arg++ = 0;
            char *end;
            value = strtoull(arg, &end, 0);
            numeric = end != arg && !*end;
            bool symbolic =
                !strcmp(line, "break") || !strcmp(line, "delete") || !strcmp(line, "print") || !strcmp(line, "watch");
            if (!numeric && !symbolic) {
                uos_puts("udbg: expected an address or line number\n");
                continue;
            }
        }
        if (!regs(&state)) { continue; }
        if (!strcmp(line, "regs")) {
            report(&state);
            for (unsigned i = 0; i < 31; ++i) {
                printf("x%u=0x%llx%s", i, (unsigned long long)state.x[i], i % 4 == 3 || i == 30 ? "\n" : " ");
            }
        } else if (!strcmp(line, "bt")) {
            frames(&state);
        } else if (!strcmp(line, "locals")) {
            locals(&state);
        } else if (!strcmp(line, "print") && arg) {
            print_named(&state, arg);
        } else if ((!strcmp(line, "watch") && arg) || (!strcmp(line, "unwatch") && !arg)) {
            bool set = !strcmp(line, "watch");
            uint64_t type, size;
            if (set && !numeric && !resolve(&state, arg, &value, &type, &size)) { value = 0; }
            if ((set && !value) || call(UOS_PTRACE_WATCH, value, 0)) {
                uos_puts("udbg: watchpoint rejected\n");
            } else {
                uos_puts(set ? "watchpoint armed\n" : "watchpoint cleared\n");
            }
        } else if (!strcmp(line, "dis")) {
            instructions(arg ? value : state.pc);
        } else if (!strcmp(line, "peek") && arg) {
            int64_t word = call(UOS_PTRACE_PEEKTEXT, value, 0);
            if (word < 0) {
                uos_puts("udbg: address is outside executable text\n");
            } else {
                printf("word=0x%08x\n", (unsigned)word);
            }
        } else if (arg && (!strcmp(line, "break") || !strcmp(line, "delete") || !strcmp(line, "line"))) {
            if (!strcmp(line, "line")) { value = value <= 65535 ? source_address((unsigned)value) : 0; }
            if (!strcmp(line, "break") || !strcmp(line, "delete")) { value = break_address(arg, numeric, value); }
            if (!breakpoint(value, !strcmp(line, "delete"))) {
                uos_puts("udbg: cannot edit breakpoint\n");
            } else {
                printf("breakpoint updated at 0x%llx\n", (unsigned long long)value);
            }
        } else if (!strcmp(line, "skip")) {
            if (call(UOS_PTRACE_SETPC, state.pc + 4, 0)) {
                uos_puts("udbg: invalid next PC\n");
            } else if (regs(&state)) {
                report(&state);
            }
        } else if (!strcmp(line, "cont") || !strcmp(line, "step") || !strcmp(line, "next")) {
            unsigned op = !strcmp(line, "cont") ? UOS_PTRACE_CONT : UOS_PTRACE_STEP;
            unsigned first = line_for(state.pc);
            bool by_dwarf = !strcmp(line, "next") && !first && have_debug;
            int64_t status = by_dwarf ? next_line(&state) : advance(op, state.pc);
            if (!strcmp(line, "next") && first) {
                for (unsigned i = 0; i < 128 && status == UOS_DEBUG_STEP && regs(&state) && line_for(state.pc) == first;
                     ++i) {
                    status = advance(UOS_PTRACE_STEP, state.pc);
                }
            }
            if (status == UOS_EOF) {
                int64_t code = uos_wait(pid);
                printf("debuggee exit=%lld\n", (long long)code);
                pid = 0;
                break;
            }
            if (status < 0) {
                uos_puts("udbg: resume failed\n");
                result = 1;
                break;
            }
            if (regs(&state)) { report(&state); }
        } else {
            uos_puts("udbg: unknown command\n");
        }
    }
    if (pid) {
        (void)uos_child_cancel(pid);
        (void)uos_wait(pid);
    }
    free((void *)symbols.data);
    free(source);
    return (int)result;
}
