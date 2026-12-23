/* Boot-CPU GDB RSP on the separately configured QEMU virt UART1. */
#include "debug_rsp.h"
#include "console.h"
#include "cpu.h"
#include "dt_property.h"
#include "mmu.h"
#include "resources.h"
#include "smp.h"

enum { UART = 0x09040000, PACKET = 1024, BREAKPOINTS = 2, WATCHPOINTS = 2, BRK_IMMEDIATE = 0x4f53 };
enum { MASK_I = 1u << 7, MASK_D = 1u << 9, STEP = 1u << 21, MDSCR_SS = 1u, MDSCR_KDE = 1u << 13, MDSCR_MDE = 1u << 15 };
static const char hex[] = "0123456789abcdef";
static uint64_t bp[BREAKPOINTS];
static struct {
    uint64_t address, bytes;
    unsigned type;
} watch[WATCHPOINTS];
static volatile uint64_t debug_watch_value;
static uint64_t original_control;
static bool enabled, attached, resumed, internal_step, user_stop;
static bool step_armed, step_irq_mask;
static char packet[PACKET], reply[PACKET];
static const char target[] =
    "<?xml version=\"1.0\"?><target><architecture>aarch64</architecture><feature name=\"org.gnu.gdb.aarch64.core\">"
    "<reg name=\"x0\" bitsize=\"64\"/><reg name=\"x1\" bitsize=\"64\"/><reg name=\"x2\" bitsize=\"64\"/>"
    "<reg name=\"x3\" bitsize=\"64\"/><reg name=\"x4\" bitsize=\"64\"/><reg name=\"x5\" bitsize=\"64\"/>"
    "<reg name=\"x6\" bitsize=\"64\"/><reg name=\"x7\" bitsize=\"64\"/><reg name=\"x8\" bitsize=\"64\"/>"
    "<reg name=\"x9\" bitsize=\"64\"/><reg name=\"x10\" bitsize=\"64\"/><reg name=\"x11\" bitsize=\"64\"/>"
    "<reg name=\"x12\" bitsize=\"64\"/><reg name=\"x13\" bitsize=\"64\"/><reg name=\"x14\" bitsize=\"64\"/>"
    "<reg name=\"x15\" bitsize=\"64\"/><reg name=\"x16\" bitsize=\"64\"/><reg name=\"x17\" bitsize=\"64\"/>"
    "<reg name=\"x18\" bitsize=\"64\"/><reg name=\"x19\" bitsize=\"64\"/><reg name=\"x20\" bitsize=\"64\"/>"
    "<reg name=\"x21\" bitsize=\"64\"/><reg name=\"x22\" bitsize=\"64\"/><reg name=\"x23\" bitsize=\"64\"/>"
    "<reg name=\"x24\" bitsize=\"64\"/><reg name=\"x25\" bitsize=\"64\"/><reg name=\"x26\" bitsize=\"64\"/>"
    "<reg name=\"x27\" bitsize=\"64\"/><reg name=\"x28\" bitsize=\"64\"/><reg name=\"x29\" bitsize=\"64\"/>"
    "<reg name=\"x30\" bitsize=\"64\"/><reg name=\"sp\" bitsize=\"64\" type=\"data_ptr\"/>"
    "<reg name=\"pc\" bitsize=\"64\" type=\"code_ptr\"/><reg name=\"cpsr\" bitsize=\"32\"/>"
    "</feature></target>";

static uint32_t rd(unsigned reg) { return *(volatile uint32_t *)(uintptr_t)(UART + reg); }
static void wr(unsigned reg, uint32_t value) { *(volatile uint32_t *)(uintptr_t)(UART + reg) = value; }

void debug_rsp_init(uintptr_t dtb, bool requested)
{
    const unsigned char *p;
    uint32_t n;
    if (!requested || !dt_property((void *)dtb, 0x200000, "/pl011@9040000", "reg", &p, &n) || n != 16 || p[4] != 9 ||
        p[5] != 4 || p[6] || p[7]) {
        return;
    }
    const struct resource_range range = {RESOURCE_MMIO, 0, UART, 4096};
    if (!resource_acquire("gdb-rsp-uart", &range, 1)) { return; }
    wr(0x30, 0);
    wr(0x38, 0);
    wr(0x44, 0x7ff);
    wr(0x24, 13);
    wr(0x28, 1);
    wr(0x2c, 0x70);
    wr(0x30, 0x301);
    enabled = true;
    console_write("GDB RSP enabled on QEMU UART1. Use debugbreak to stop.\n");
}

static int get(void)
{
    while (rd(0x18) & 0x10) { __asm__ volatile("yield"); }
    return (int)(rd(0) & 255);
}

static void put(char c)
{
    while (rd(0x18) & 0x20) { __asm__ volatile("yield"); }
    wr(0, (unsigned char)c);
}

static int digit(int c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool number(const char **p, uint64_t *value)
{
    int d = digit(**p);
    if (d < 0) { return false; }
    uint64_t n = 0;
    for (; d >= 0; d = digit(*++*p)) {
        if (n > UINT64_MAX / 16) { return false; }
        n = n * 16 + (unsigned)d;
    }
    *value = n;
    return true;
}

static void send(const char *text)
{
    uint8_t sum = 0;
    put('$');
    for (; *text; ++text) {
        if (*text == '$' || *text == '#' || *text == '}' || *text == '*') {
            put('}');
            sum += '}';
            uint8_t escaped = (uint8_t)*text ^ 32;
            put((char)escaped);
            sum += escaped;
        } else {
            put(*text);
            sum += (uint8_t)*text;
        }
    }
    put('#');
    put(hex[sum >> 4]);
    put(hex[sum & 15]);
}

static void receive(void)
{
    for (;;) {
        while (get() != '$') {}
        uint8_t sum = 0;
        unsigned length = 0;
        bool overflow = false;
        int c;
        while ((c = get()) != '#') {
            sum += (uint8_t)c;
            if (c == '}') {
                c = get();
                sum += (uint8_t)c;
                c ^= 32;
            }
            if (length + 1 < sizeof(packet)) {
                packet[length++] = (char)c;
            } else {
                overflow = true;
            }
        }
        int hi = digit(get()), lo = digit(get());
        if (!overflow && hi >= 0 && lo >= 0 && (unsigned)(hi * 16 + lo) == sum) {
            packet[length] = 0;
            put('+');
            return;
        }
        put('-');
    }
}

static const char *prefix(const char *p, const char *match)
{
    while (*match && *match == *p) {
        ++p;
        ++match;
    }
    return *match ? NULL : p;
}

static char *word(char *out, uint64_t n, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; ++i) {
        *out++ = hex[(n >> 4) & 15];
        *out++ = hex[n & 15];
        n >>= 8;
    }
    *out = 0;
    return out;
}

static uint64_t reg(const struct exception_frame *f, unsigned index)
{
    if (index < 31) { return f->x[index]; }
    if (index == 32) { return f->elr; }
    if (index == 33) { return f->spsr; }
    uint64_t sp = (uintptr_t)f + sizeof(*f);
    if (user_stop) { __asm__ volatile("mrs %0, sp_el0" : "=r"(sp)); }
    return sp;
}

static const char *memory(const char *p)
{
    uint64_t address, length;
    if (!number(&p, &address) || *p++ != ',' || !number(&p, &length) || *p || length > (sizeof(reply) - 1) / 2 ||
        address > UINT64_MAX - length) {
        return "E01";
    }
    uint8_t bytes[(sizeof(reply) - 1) / 2];
    for (uint64_t i = 0; i < length; ++i) {
        if (!debug_read_byte(address + i, user_stop, &bytes[i])) { return "E0e"; }
    }
    char *out = reply;
    for (uint64_t i = 0; i < length; ++i) { out = word(out, bytes[i], 1); }
    *out = 0;
    return reply;
}

static const char *features(const char *p)
{
    uint64_t offset, count;
    if (!number(&p, &offset) || *p++ != ',' || !number(&p, &count) || *p || offset >= sizeof(target)) { return "E01"; }
    if (count > sizeof(reply) - 2) { count = sizeof(reply) - 2; }
    uint64_t left = sizeof(target) - 1 - offset;
    reply[0] = count < left ? 'm' : 'l';
    if (count > left) { count = left; }
    for (uint64_t i = 0; i < count; ++i) { reply[1 + i] = target[offset + i]; }
    reply[1 + count] = 0;
    return reply;
}

static const char *breakpoint(const char *p, bool add)
{
    uint64_t address, kind;
    if (*p < '0' || *p > '4' || p[1] != ',') { return "E01"; }
    unsigned type = (unsigned)(*p - '0');
    p += 2;
    if (!number(&p, &address)) { return "E01"; }
    if (*p++ != ',' || !number(&p, &kind) || *p || !address || address >= MMU_VA_LIMIT) { return "E01"; }
    if (type >= 2) {
        if (!kind || kind > 8 - (address & 7)) { return "E01"; }
        for (unsigned i = 0; i < WATCHPOINTS; ++i) {
            if (watch[i].type == type && watch[i].address == address && watch[i].bytes == kind) {
                if (!add) { watch[i].type = 0; }
                return "OK";
            }
        }
        if (!add) { return "OK"; }
        for (unsigned i = 0; i < WATCHPOINTS; ++i) {
            if (!watch[i].type) {
                watch[i].address = address;
                watch[i].bytes = kind;
                watch[i].type = type;
                return "OK";
            }
        }
        return "E1c";
    }
    if (kind != 4 || (address & 3)) { return "E01"; }
    for (unsigned i = 0; i < BREAKPOINTS; ++i) {
        if (bp[i] == address) {
            if (!add) { bp[i] = 0; }
            return "OK";
        }
    }
    if (!add) { return "OK"; }
    for (unsigned i = 0; i < BREAKPOINTS; ++i) {
        if (!bp[i]) {
            bp[i] = address;
            return "OK";
        }
    }
    return "E1c";
}

static uint64_t watch_control(unsigned i)
{
    if (!watch[i].type) { return 0; }
    unsigned access = watch[i].type == 2 ? 2 : watch[i].type == 3 ? 1 : 3;
    uint64_t lanes = ((1ULL << watch[i].bytes) - 1) << (watch[i].address & 7);
    return (lanes << 5) | (access << 3) | 7; /* BAS, LSC, EL0/EL1 PAC and enable. */
}

static void program_debug(bool stepping, uint64_t skip, bool skip_watch)
{
    uint64_t b0 = bp[0] && bp[0] != skip ? 0x1e7 : 0;
    uint64_t b1 = bp[1] && bp[1] != skip ? 0x1e7 : 0;
    uint64_t control = original_control;
    if (attached) {
        control |= MDSCR_MDE;
        if (stepping && user_stop) {
            control &= ~(uint64_t)MDSCR_KDE;
        } else {
            control |= MDSCR_KDE;
        }
        if (stepping) { control |= MDSCR_SS; }
    }
    __asm__ volatile(
        "msr dbgbvr0_el1,%0; msr dbgbvr1_el1,%1; msr dbgbcr0_el1,%2; msr dbgbcr1_el1,%3; msr mdscr_el1,%4; isb" ::"r"(
            bp[0]),
        "r"(bp[1]), "r"(b0), "r"(b1), "r"(control)
        : "memory");
    __asm__ volatile("msr dbgwvr0_el1,%0; msr dbgwvr1_el1,%1; msr dbgwcr0_el1,%2; msr dbgwcr1_el1,%3; isb" ::"r"(
                         watch[0].address & ~7ULL),
                     "r"(watch[1].address & ~7ULL), "r"(skip_watch ? 0 : watch_control(0)),
                     "r"(skip_watch ? 0 : watch_control(1))
                     : "memory");
}

bool debug_rsp_attached(void) { return attached; }

bool debug_rsp_command(const char *line)
{
    const char *startup = prefix(line, "smpstart");
    if (attached && startup && (!*startup || *startup == ' ')) {
        console_write("Detach GDB before starting secondary CPUs.\n");
        return true;
    }
    const char *end = prefix(line, "debugwatch");
    if (end && !*end) {
        debug_watch_value = debug_watch_value + 1;
        console_write("Watchpoint test value=");
        console_u64(debug_watch_value);
        console_write("\n");
        return true;
    }
    end = prefix(line, "debugbreak");
    if (!end || *end) { return false; }
    struct smp_worker_counts state = smp_count_workers();
    if (!enabled || state.ready || state.transitioning || !mmu_ensure_enabled()) {
        console_write("Debugger needs UART1, ouros.debug=on and the boot CPU alone.\n");
        return true;
    }
    if (!attached) {
        __asm__ volatile("mrs %0, mdscr_el1" : "=r"(original_control));
        attached = true;
    }
    console_write("GDB RSP waiting on UART1.\n");
    __asm__ volatile("brk #0x4f53; nop; nop" ::: "memory");
    console_write("GDB RSP continued.\n");
    return true;
}

bool debug_rsp_exception(struct exception_frame *f)
{
    if (!attached || (f->vector != 4 && f->vector != 8)) { return false; }
    unsigned kind = (unsigned)(f->esr >> 26) & 63;
    bool trap = kind == 0x3c && (f->esr & 65535) == BRK_IMMEDIATE;
    bool step = kind == 0x32 || kind == 0x33, hit = kind == 0x30 || kind == 0x31;
    bool watched = kind == 0x34 || kind == 0x35;
    if (!trap && !step && !hit && !watched) { return false; }
    /* ERET restores the step bit only while debug exceptions are masked
     * at the exception handler's current level. */
    __asm__ volatile("msr daifset, #8" ::: "memory");
    if (trap) { f->elr += 4; }
    user_stop = f->vector == 8;
    f->spsr &= ~(uint64_t)(MASK_D | STEP);
    if (step_armed) {
        if (!step_irq_mask) { f->spsr &= ~(uint64_t)MASK_I; }
        step_armed = false;
    }
    if (step && internal_step) {
        internal_step = false;
        program_debug(false, 0, false);
        return true;
    }
    char stop[64] = "T05thread:1;";
    if (watched && !(f->esr & (1u << 10))) {
        bool write = (f->esr & (1u << 6)) != 0;
        for (unsigned i = 0; i < WATCHPOINTS; ++i) {
            if (!watch[i].type || f->far < watch[i].address || f->far - watch[i].address >= watch[i].bytes ||
                (watch[i].type == 2 && !write) || (watch[i].type == 3 && write)) {
                continue;
            }
            const char *field = watch[i].type == 2 ? "watch:" : watch[i].type == 3 ? "rwatch:" : "awatch:";
            char *out = stop + 12;
            while (*field) { *out++ = *field++; }
            for (unsigned n = 16; n; --n) { *out++ = hex[(watch[i].address >> ((n - 1) * 4)) & 15]; }
            *out++ = ';';
            *out = 0;
            break;
        }
    }
    if (resumed) {
        send(stop);
        resumed = false;
    }
    for (;;) {
        receive();
        const char *response = "", *args;
        uint64_t id;
        bool stepping = false, continue_now = false;
        if (prefix(packet, "qSupported")) {
            response = "PacketSize=3ff;qXfer:features:read+;hwbreak+;swbreak+";
        } else if ((args = prefix(packet, "qXfer:features:read:target.xml:"))) {
            response = features(args);
        } else if (prefix(packet, "qAttached")) {
            response = "1";
        } else if (prefix(packet, "qC")) {
            response = "QC1";
        } else if (prefix(packet, "qfThreadInfo")) {
            response = "m1";
        } else if (prefix(packet, "qsThreadInfo")) {
            response = "l";
        } else if (packet[0] == '?') {
            response = stop;
        } else if (packet[0] == 'H' || packet[0] == 'T' || prefix(packet, "qSymbol:")) {
            response = "OK";
        } else if (packet[0] == 'g' && !packet[1]) {
            char *out = reply;
            for (unsigned i = 0; i < 34; ++i) { out = word(out, reg(f, i), i == 33 ? 4 : 8); }
            response = reply;
        } else if (packet[0] == 'p') {
            args = packet + 1;
            if (number(&args, &id) && !*args && id < 34) {
                (void)word(reply, reg(f, (unsigned)id), id == 33 ? 4 : 8);
                response = reply;
            } else {
                response = "E01";
            }
        } else if (packet[0] == 'm') {
            response = memory(packet + 1);
        } else if (packet[0] == 'Z' || packet[0] == 'z') {
            response = breakpoint(packet + 1, packet[0] == 'Z');
        } else if (prefix(packet, "vCont?")) {
            response = "vCont;c;s";
        } else if ((!packet[1] && packet[0] == 's') || prefix(packet, "vCont;s")) {
            continue_now = stepping = true;
        } else if ((!packet[1] && packet[0] == 'c') || prefix(packet, "vCont;c")) {
            continue_now = true;
        } else if (packet[0] == 'D') {
            send("OK");
            attached = false;
            resumed = false;
            bp[0] = bp[1] = 0;
            for (unsigned i = 0; i < WATCHPOINTS; ++i) { watch[i].type = 0; }
            program_debug(false, 0, false);
            return true;
        }
        if (continue_now) {
            internal_step = !stepping && (watched || (hit && (bp[0] == f->elr || bp[1] == f->elr)));
            if (stepping || internal_step) {
                /* A pending scheduler tick must wait until the step stops. */
                step_armed = true;
                step_irq_mask = (f->spsr & MASK_I) != 0;
                f->spsr |= STEP | MASK_I;
            }
            program_debug(stepping || internal_step, hit ? f->elr : 0, watched);
            resumed = true;
            return true;
        }
        send(response);
    }
}
