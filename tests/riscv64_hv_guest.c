#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

extern void rv_guest_sec_entry(void);
extern void rv_guest_trap(void);
extern void rv_guest_enter_vu(uint64_t entry, uint64_t sp, uint64_t mode, uint64_t len);
extern const unsigned char rv_vu_payload[], rv_vu_payload_end[];

enum { VU_USER_CODE = 0x40000000ULL, VU_USER_STACK = 0x40001000ULL, PAGE = 4096 };

static volatile uint64_t sec_ready, sec_hart, sec_arg, smp_turn, smp_done, sec_ipi_seen;
static volatile uint64_t four_ready, four_release, four_count[4];
struct guest_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
};
struct guest_queue {
    _Alignas(16) struct guest_desc desc[4];
    _Alignas(2) volatile uint16_t avail[6];
    _Alignas(4) volatile uint32_t used[9];
};
static struct guest_queue block_queue, console_tx, console_rx;
static struct {
    uint32_t type, reserved;
    uint64_t sector;
} disk_request;
static unsigned char disk_data[512], disk_status, console_input[8];
static const char console_text[] = "PASS: RV64 VirtIO console TX.\n";
static volatile uint64_t timer_irq_seen, vu_fault_seen;
static volatile int vu_exit_status;

static uint64_t *const vs_l2 = (uint64_t *)(uintptr_t)0x80010000ULL;
static uint64_t *const vs_l1_k = (uint64_t *)(uintptr_t)0x80011000ULL;
static uint64_t *const vs_l1_u = (uint64_t *)(uintptr_t)0x80012000ULL;
static uint64_t *const vs_l0_u = (uint64_t *)(uintptr_t)0x80013000ULL;
static unsigned char *const vu_code_gpa = (unsigned char *)(uintptr_t)0x80014000ULL;
static unsigned char *const vu_stack_gpa = (unsigned char *)(uintptr_t)0x80015000ULL;

static uint64_t sbi(unsigned long eid, unsigned long fid, unsigned long a0, unsigned long a1, unsigned long a2)
{
    register unsigned long r0 __asm__("a0") = a0;
    register unsigned long r1 __asm__("a1") = a1;
    register unsigned long r2 __asm__("a2") = a2;
    register unsigned long r6 __asm__("a6") = fid;
    register unsigned long r7 __asm__("a7") = eid;
    __asm__ volatile("ecall" : "+r"(r0), "+r"(r1) : "r"(r2), "r"(r6), "r"(r7) : "memory");
    return (uint64_t)r0;
}

static long sbi_val(unsigned long eid, unsigned long fid, unsigned long a0, unsigned long a1, unsigned long a2)
{
    register unsigned long r0 __asm__("a0") = a0;
    register unsigned long r1 __asm__("a1") = a1;
    register unsigned long r2 __asm__("a2") = a2;
    register unsigned long r6 __asm__("a6") = fid;
    register unsigned long r7 __asm__("a7") = eid;
    __asm__ volatile("ecall" : "+r"(r0), "+r"(r1) : "r"(r2), "r"(r6), "r"(r7) : "memory");
    return (long)r1;
}

static uint64_t rdtime_now(void)
{
    uint64_t t;
    __asm__ volatile("rdtime %0" : "=r"(t));
    return t;
}

static void g_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (size_t i = 0; i < n; ++i) { d[i] = s[i]; }
}

static void g_memset(void *dst, uint8_t v, size_t n)
{
    uint8_t *d = dst;
    for (size_t i = 0; i < n; ++i) { d[i] = v; }
}

static size_t g_len(const char *s)
{
    size_t n = 0;
    while (s[n]) { ++n; }
    return n;
}

static void g_puts(const char *s)
{
    size_t n = g_len(s);
    if (n) { (void)sbi(0x4442434eUL, 0, n, (uintptr_t)s, 0); }
}

static bool g_same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool g_prefix(const char *line, const char *pre)
{
    while (*pre) {
        if (*line++ != *pre++) { return false; }
    }
    return *line == 0 || *line == ' ';
}

unsigned guest_trap_handler(uint64_t *regs, uint64_t cause, uint64_t stval)
{
    if (cause >> 63) {
        unsigned irq = (unsigned)(cause & 0xffffu);
        if (irq == 1) {
            __asm__ volatile("csrci sip,2" ::: "memory");
            __atomic_store_n(&sec_ipi_seen, 1, __ATOMIC_RELEASE);
        } else if (irq == 5) {
            (void)sbi(0x54494d45UL, 0, UINT64_MAX, 0, 0);
            __atomic_store_n(&timer_irq_seen, 1, __ATOMIC_RELEASE);
        }
        return 0;
    }
    if (cause == 13 && stval == 0x80000000ULL) {
        __atomic_store_n(&vu_fault_seen, 1, __ATOMIC_RELEASE);
        regs[32] += 4;
        return 0;
    }
    if (cause == 8) {
        uint64_t call = regs[17];
        if (call == 1) {
            uint64_t addr = regs[10], len = regs[11];
            if (len <= 256 && addr >= VU_USER_STACK && addr - VU_USER_STACK + len <= PAGE) {
                const char *src = (const char *)(vu_stack_gpa + (addr - VU_USER_STACK));
                (void)sbi(0x4442434eUL, 0, len, (uintptr_t)src, 0);
                regs[10] = len;
            } else {
                regs[10] = (uint64_t)-2L;
            }
            regs[32] += 4;
            return 0;
        }
        if (call == 0) {
            vu_exit_status = (int)regs[10];
            return 1;
        }
        regs[10] = (uint64_t)-1L;
        regs[32] += 4;
        return 0;
    }
    g_puts("FAIL: unexpected guest trap\n");
    return 1;
}

void guest_secondary_main(unsigned long hart, unsigned long arg)
{
    if (arg == 4 && hart > 0 && hart < 4) {
        __atomic_fetch_or(&four_ready, 1ULL << hart, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&four_release, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&four_count[hart], 1, __ATOMIC_RELAXED);
        }
        (void)sbi(0x48534dUL, 1, 0, 0, 0);
        for (;;) { __asm__ volatile("wfi"); }
    }
    __asm__ volatile("csrw sscratch,zero; csrw stvec,%0" ::"r"(rv_guest_trap) : "memory");
    __asm__ volatile("li t0,2; csrw sie,t0; csrsi sstatus,2" ::: "memory");
    sec_hart = hart;
    sec_arg = arg;
    __atomic_store_n(&sec_ready, 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 500; ++i) {
        while (__atomic_load_n(&smp_turn, __ATOMIC_ACQUIRE) != 1) {}
        __atomic_store_n(&smp_done, __atomic_load_n(&smp_done, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
        __atomic_store_n(&smp_turn, 2, __ATOMIC_RELEASE);
    }
    while (!__atomic_load_n(&sec_ipi_seen, __ATOMIC_ACQUIRE)) { __asm__ volatile("wfi" ::: "memory"); }
    (void)sbi(0x48534dUL, 1, 0, 0, 0);
}

static void cpusmp_cmd(void)
{
    if ((long)sbi(0x48534dUL, 2, 2, 0, 0) != -3L) {
        g_puts("FAIL: RV64 HSM bad hart check\n");
        return;
    }
    sec_ready = sec_hart = sec_arg = sec_ipi_seen = 0;
    __atomic_store_n(&smp_turn, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&smp_done, 0, __ATOMIC_RELEASE);
    if ((long)sbi(0x48534dUL, 0, 1, (uintptr_t)rv_guest_sec_entry, 0x52563634ULL) != 0) {
        g_puts("FAIL: RV64 HSM hart_start\n");
        return;
    }
    if ((long)sbi(0x48534dUL, 0, 1, (uintptr_t)rv_guest_sec_entry, 0) >= 0) {
        g_puts("FAIL: RV64 HSM duplicate hart_start\n");
        return;
    }
    while (!__atomic_load_n(&sec_ready, __ATOMIC_ACQUIRE)) {}
    uint64_t t0 = rdtime_now();
    for (unsigned i = 0; i < 500; ++i) {
        __atomic_store_n(&smp_turn, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&smp_turn, __ATOMIC_ACQUIRE) != 2) {}
    }
    uint64_t t1 = rdtime_now();
    (void)sbi(0x735049UL, 0, 2, 0, 0);
    while (sbi_val(0x48534dUL, 2, 1, 0, 0) == 0) { __asm__ volatile("wfi" ::: "memory"); }
    uint64_t ms = ((t1 - t0) * 1000) / 10000000ULL, done = __atomic_load_n(&smp_done, __ATOMIC_ACQUIRE);
    char msg[] = "smp ms=0000 n=0000\n";
    uint64_t v = ms;
    for (int i = 3; i >= 0; --i, v /= 10) { msg[7 + i] = (char)('0' + (v % 10)); }
    v = done;
    for (int i = 3; i >= 0; --i, v /= 10) { msg[14 + i] = (char)('0' + (v % 10)); }
    g_puts(msg);
    bool ok = sec_hart == 1 && sec_arg == 0x52563634ULL && sec_ipi_seen == 1 && done == 500 && ms < 500;
    g_puts(ok ? "PASS: RV64 guest true SMP ping-pong and IPI.\n" : "FAIL: RV64 SMP ping-pong.\n");
}

static void timer_cmd(void)
{
    __asm__ volatile("csrw sscratch,zero; csrw stvec,%0" ::"r"(rv_guest_trap) : "memory");
    __atomic_store_n(&timer_irq_seen, 0, __ATOMIC_RELEASE);
    __asm__ volatile("li t0,32; csrw sie,t0; csrsi sstatus,2" ::: "memory");
    (void)sbi(0x54494d45UL, 0, rdtime_now() + 100000ULL, 0, 0);
    while (!__atomic_load_n(&timer_irq_seen, __ATOMIC_ACQUIRE)) { __asm__ volatile("wfi" ::: "memory"); }
    __asm__ volatile("csrci sstatus,2; csrw sie,zero" ::: "memory");
    g_puts("PASS: RV64 guest virtual timer IRQ.\n");
}

static void four_start(void)
{
    four_ready = four_release = 0;
    for (unsigned i = 1; i < 4; ++i) {
        four_count[i] = 0;
        if (sbi(0x48534dUL, 0, i, (uintptr_t)rv_guest_sec_entry, 4)) {
            g_puts("FAIL: four-hart start\n");
            return;
        }
    }
    while (__atomic_load_n(&four_ready, __ATOMIC_ACQUIRE) != 14) {}
    for (unsigned i = 1; i < 4; ++i) {
        while (__atomic_load_n(&four_count[i], __ATOMIC_RELAXED) < 100) {}
    }
    g_puts("PASS: four RV64 guest harts active.\n");
}

static void four_finish(void)
{
    if (four_ready != 14) {
        g_puts("FAIL: four-hart checkpoint state\n");
        return;
    }
    __atomic_store_n(&four_release, 1, __ATOMIC_RELEASE);
    for (unsigned i = 1; i < 4; ++i) {
        while (sbi_val(0x48534dUL, 2, i, 0, 0) == 0) {}
        if (four_count[i] < 100) {
            g_puts("FAIL: four-hart progress\n");
            return;
        }
    }
    g_puts("PASS: four RV64 guest harts restored and joined.\n");
}

static void mmio_write(uintptr_t base, unsigned offset, uint32_t value)
{
    __asm__ volatile(".option push; .option norvc; sw %0,0(%1); .option pop" ::"r"(value), "r"(base + offset)
                     : "memory");
}
static uint32_t mmio_read(uintptr_t base, unsigned offset)
{
    uint32_t value;
    __asm__ volatile(".option push; .option norvc; lw %0,0(%1); .option pop"
                     : "=r"(value)
                     : "r"(base + offset)
                     : "memory");
    return value;
}
static void mmio_address(uintptr_t base, unsigned offset, uintptr_t address)
{
    mmio_write(base, offset, (uint32_t)address);
    mmio_write(base, offset + 4, (uint32_t)(address >> 32));
}
static void queue_setup(uintptr_t base, unsigned queue, struct guest_queue *q)
{
    g_memset(q, 0, sizeof(*q));
    mmio_write(base, 0x30, queue);
    mmio_write(base, 0x38, 4);
    mmio_address(base, 0x80, (uintptr_t)q->desc);
    mmio_address(base, 0x90, (uintptr_t)q->avail);
    mmio_address(base, 0xa0, (uintptr_t)q->used);
    mmio_write(base, 0x44, 1);
}
static bool device_init(uintptr_t base, unsigned id, unsigned low)
{
    if (mmio_read(base, 0) != 0x74726976 || mmio_read(base, 4) != 2 || mmio_read(base, 8) != id) { return false; }
    mmio_write(base, 0x70, 0);
    mmio_write(base, 0x70, 3);
    mmio_write(base, 0x24, 0);
    mmio_write(base, 0x20, low);
    mmio_write(base, 0x24, 1);
    mmio_write(base, 0x20, 1);
    mmio_write(base, 0x70, 11);
    return mmio_read(base, 0x70) == 11;
}
static void device_test(void)
{
    const uintptr_t blk = 0xa000000, con = 0xa000200;
    if (!device_init(blk, 2, 32) || mmio_read(blk, 0x100) != 1 || !device_init(con, 3, 0)) {
        g_puts("FAIL: RV64 device discovery\n");
        return;
    }
    queue_setup(blk, 0, &block_queue);
    mmio_write(blk, 0x70, 15);
    disk_status = 255;
    block_queue.desc[0] = (struct guest_desc){(uintptr_t)&disk_request, 16, 1, 1};
    block_queue.desc[1] = (struct guest_desc){(uintptr_t)disk_data, 512, 3, 2};
    block_queue.desc[2] = (struct guest_desc){(uintptr_t)&disk_status, 1, 2, 0};
    block_queue.avail[2] = 0;
    block_queue.avail[1] = 1;
    mmio_write(blk, 0x50, 0);
    if (block_queue.used[0] >> 16 != 1 || disk_status || disk_data[0] != 0x5a || disk_data[511] != 0x5a ||
        !(mmio_read(blk, 0x60) & 1)) {
        g_puts("FAIL: RV64 VirtIO block read\n");
        return;
    }
    mmio_write(blk, 0x64, 1);
    disk_request.type = 1;
    disk_status = 255;
    block_queue.desc[1].flags = 1;
    block_queue.avail[3] = 0;
    block_queue.avail[1] = 2;
    mmio_write(blk, 0x50, 0);
    if (block_queue.used[0] >> 16 != 2 || disk_status != 1) {
        g_puts("FAIL: RV64 VirtIO read-only disk\n");
        return;
    }
    block_queue.desc[0].next = 0;
    block_queue.avail[4] = 0;
    block_queue.avail[1] = 3;
    mmio_write(blk, 0x50, 0);
    if (!(mmio_read(blk, 0x70) & 64) || (block_queue.used[0] >> 16) != 2) {
        g_puts("FAIL: RV64 VirtIO malformed chain\n");
        return;
    }
    g_puts("PASS: RV64 VirtIO block read and write rejection.\n");
    queue_setup(con, 0, &console_rx);
    queue_setup(con, 1, &console_tx);
    mmio_write(con, 0x70, 15);
    console_tx.desc[0] = (struct guest_desc){(uintptr_t)console_text, sizeof(console_text) - 1, 0, 0};
    console_tx.avail[1] = 1;
    mmio_write(con, 0x50, 1);
    if (console_tx.used[0] >> 16 != 1) {
        g_puts("FAIL: RV64 VirtIO console queue\n");
        return;
    }
    console_rx.desc[0] = (struct guest_desc){(uintptr_t)console_input, 3, 2, 0};
    console_rx.avail[1] = 1;
    mmio_write(con, 0x50, 0);
    g_puts("RV64 VirtIO console RX ready.\n");
    while (!(console_rx.used[0] >> 16)) {}
    if (console_input[0] != 'x' || console_input[1] != 'y' || console_input[2] != 'z') {
        g_puts("FAIL: RV64 VirtIO console RX\n");
        return;
    }
    g_puts("PASS: RV64 VirtIO console RX.\n");
}

static void device_restore_test(void)
{
    const uintptr_t blk = 0xa000000, con = 0xa000200;
    if (!(mmio_read(blk, 0x70) & 64) || mmio_read(con, 0x70) != 15 || console_rx.used[0] >> 16 != 1 ||
        console_tx.used[0] >> 16 != 1) {
        g_puts("FAIL: RV64 VirtIO checkpoint queues\n");
        return;
    }
    if (!device_init(blk, 2, 32)) {
        g_puts("FAIL: RV64 VirtIO block reset\n");
        return;
    }
    queue_setup(blk, 0, &block_queue);
    mmio_write(blk, 0x70, 15);
    disk_request.type = 0;
    disk_status = 255;
    disk_data[0] = 0;
    block_queue.desc[0] = (struct guest_desc){(uintptr_t)&disk_request, 16, 1, 1};
    block_queue.desc[1] = (struct guest_desc){(uintptr_t)disk_data, 512, 3, 2};
    block_queue.desc[2] = (struct guest_desc){(uintptr_t)&disk_status, 1, 2, 0};
    block_queue.avail[1] = 1;
    mmio_write(blk, 0x50, 0);
    if ((block_queue.used[0] >> 16) != 1 || disk_status || disk_data[0] != 0x5a || disk_data[511] != 0x5a) {
        g_puts("FAIL: RV64 VirtIO restored disk\n");
        return;
    }
    g_puts("PASS: RV64 VirtIO queue state and immutable disk restored.\n");
}

static void setup_vu_tables(void)
{
    g_memset(vs_l2, 0, PAGE);
    g_memset(vs_l1_k, 0, PAGE);
    g_memset(vs_l1_u, 0, PAGE);
    g_memset(vs_l0_u, 0, PAGE);
    g_memset(vu_code_gpa, 0, PAGE);
    g_memset(vu_stack_gpa, 0, PAGE);
    /* Map 0x80000000..0x8003ffff as VS-only (no U bit). */
    vs_l2[2] = (((uintptr_t)vs_l1_k >> 12) << 10) | 1ULL;
    vs_l1_k[0] = (0x80000000ULL >> 12) << 10 | 0xcfULL;
    /* Map VU_USER_CODE (0x40000000) U+RX and VU_USER_STACK (0x40001000) U+RW. */
    vs_l2[1] = (((uintptr_t)vs_l1_u >> 12) << 10) | 1ULL;
    vs_l1_u[0] = (((uintptr_t)vs_l0_u >> 12) << 10) | 1ULL;
    vs_l0_u[0] = (((uintptr_t)vu_code_gpa >> 12) << 10) | 0x5bULL;
    vs_l0_u[1] = (((uintptr_t)vu_stack_gpa >> 12) << 10) | 0xd7ULL;
    size_t plen = (uintptr_t)rv_vu_payload_end - (uintptr_t)rv_vu_payload;
    if (plen <= PAGE) { g_memcpy(vu_code_gpa, rv_vu_payload, plen); }
}

static void run_vu_task(bool interactive, const char *text)
{
    setup_vu_tables();
    size_t len = 0;
    if (!interactive) {
        static const char pass_msg[] = "PASS: RV64 VU-mode EL0 write, Sv39 isolation, and exit.\n";
        len = sizeof(pass_msg) - 1;
        g_memcpy(vu_stack_gpa, pass_msg, len);
    } else {
        const char pre[] = "VU echo: ";
        g_memcpy(vu_stack_gpa, pre, sizeof(pre) - 1);
        size_t tlen = g_len(text);
        if (tlen > 200) { tlen = 200; }
        g_memcpy(vu_stack_gpa + sizeof(pre) - 1, text, tlen);
        vu_stack_gpa[sizeof(pre) - 1 + tlen] = '\n';
        len = sizeof(pre) - 1 + tlen + 1;
    }
    vu_fault_seen = 0;
    vu_exit_status = -1;
    __asm__ volatile("csrw sscratch,zero; csrw stvec,%0" ::"r"(rv_guest_trap) : "memory");
    uint64_t satp = (UINT64_C(8) << 60) | ((uintptr_t)vs_l2 >> 12);
    __asm__ volatile("csrw satp,%0; sfence.vma; fence.i" ::"r"(satp) : "memory");
    rv_guest_enter_vu(VU_USER_CODE, VU_USER_STACK + PAGE, interactive ? 1 : 0, len);
    __asm__ volatile("csrw satp,zero; sfence.vma" ::: "memory");
    if (!interactive && (!vu_fault_seen || vu_exit_status != 77)) { g_puts("FAIL: RV64 VU-mode EL0 check.\n"); }
}

void guest_main(void)
{
    if (sbi_val(0x10UL, 3, 0x48534dUL, 0, 0) <= 0) {
        g_puts("FAIL: SBI HSM unavailable\n");
        return;
    }
    g_puts("OurOS RV64 H guest shell\n");
    char line[128];
    unsigned used = 0;
    for (;;) {
        long ch = (long)sbi(0x02UL, 0, 0, 0, 0);
        if (ch < 0) {
            __asm__ volatile("wfi" ::: "memory");
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (!used) { continue; }
            line[used] = 0;
            used = 0;
            if (g_same(line, "quit")) { return; }
            if (g_same(line, "el0")) {
                run_vu_task(false, NULL);
            } else if (g_prefix(line, "vu")) {
                const char *arg = line + 2;
                while (*arg == ' ') { ++arg; }
                run_vu_task(true, arg);
            } else if (g_same(line, "timer")) {
                timer_cmd();
            } else if (g_same(line, "cpusmp")) {
                cpusmp_cmd();
            } else if (g_same(line, "fourstart")) {
                four_start();
            } else if (g_same(line, "fourfinish")) {
                four_finish();
            } else if (g_same(line, "devices")) {
                device_test();
            } else if (g_same(line, "devicescheck")) {
                device_restore_test();
            } else if (g_same(line, "fault")) {
                (void)*(volatile uint64_t *)(uintptr_t)0x80100000ULL;
            } else {
                g_puts("el0 | vu TEXT | timer | cpusmp | fault | quit\n");
            }
        } else if ((ch == 8 || ch == 127) && used) {
            --used;
        } else if (ch >= 32 && ch < 127 && used + 1 < sizeof(line)) {
            line[used++] = (char)ch;
        }
    }
}
