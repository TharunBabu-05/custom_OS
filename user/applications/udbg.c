
#include "native_object.h"
#include "dwarf_line.h"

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

static void frames(const struct uos_debug_regs *r)
{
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
static void load_symbols(const char *program)
{
    struct uos_entry entry;
    if (uos_stat(program, &entry) || entry.bytes < 64 || entry.bytes > 8 * 1024 * 1024) { return; }
    unsigned char *data = malloc((size_t)entry.bytes);
    size_t bytes;
    if (data && dev_read(program, data, (size_t)entry.bytes, &bytes) && bytes >= 64 &&
        !memcmp(data, "\177ELF\2\1\1", 7) && le(data + 16, 2) == 2) {
        symbols = (struct blob){data, bytes};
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
        "regs | bt | watch ADDRESS | unwatch | dis [ADDRESS] | peek ADDRESS | break ADDRESS | line N | delete ADDRESS | step | next | cont | skip | quit\n");
    for (;;) {
        uos_puts("udbg> ");
        int64_t length = uos_readline(line, sizeof(line));
        if (length < 0 || !strcmp(line, "quit")) { break; }
        char *arg = strchr(line, ' ');
        uint64_t value = 0;
        if (arg) {
            *arg++ = 0;
            char *end;
            value = strtoull(arg, &end, 0);
            if (end == arg || *end) {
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
        } else if ((!strcmp(line, "watch") && arg) || (!strcmp(line, "unwatch") && !arg)) {
            bool set = !strcmp(line, "watch");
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
            int64_t status = advance(op, state.pc);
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
