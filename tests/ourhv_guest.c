#include "ourhv_abi.h"
#include <stdbool.h>
#include <stddef.h>
#define GV_SMALL __attribute__((noinline))

enum { QUEUE = 8, NEXT = 1, WRITE = 2 };
struct item {
    uint64_t address;
    uint32_t bytes;
    uint16_t flags, next;
};
struct used_item {
    uint32_t id, bytes;
};
struct queue {
    struct item desc[QUEUE];
    struct {
        uint16_t flags, index, items[QUEUE];
    } avail;
    _Alignas(4) volatile struct {
        uint16_t flags, index;
        struct used_item items[QUEUE];
    } used;
};

static _Alignas(16) struct queue block, rx, tx;
static _Alignas(16) struct queue net_rx, net_tx;
static unsigned char sector[512], input[64], output[256];
static volatile uint8_t status;
static struct {
    uint32_t op, reserved;
    uint64_t sector;
} request;
static volatile unsigned timer_seen;
static volatile unsigned network_seen;
static volatile unsigned secondary_ready, sgi_seen;
static volatile uint64_t smp_turn, smp_count;
static unsigned four_ready[HV_MAX_VCPUS], four_sgi[HV_MAX_VCPUS];
static uint16_t nat_rx_seen;

/* Place NAT frame buffers in DATA at 0x12000..0x15fff so non-NAT checkpoints
 * dirty only a single 4 KiB BSS page at 0x10000. */
#define NAT_RX_BUFS ((uint8_t (*)[12 + HV_FRAME_MAX])(uintptr_t)0x12000)
#define NAT_TX_BUF ((uint8_t *)(uintptr_t)0x15080)
#define NAT_SCRATCH_RX ((uint8_t *)(uintptr_t)0x15680)
#define NAT_SCRATCH_PKT ((uint8_t *)(uintptr_t)0x15d00)
enum { NAT_RX_SLOTS = 4 };
extern void guest_secondary_start(void);
extern bool guest_fp_checkpoint(void);
static uint32_t read_reg(uint64_t base, unsigned offset) { return *(volatile uint32_t *)(uintptr_t)(base + offset); }
static void write_reg(uint64_t base, unsigned offset, uint32_t value)
{ *(volatile uint32_t *)(uintptr_t)(base + offset) = value; }
static void barrier(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static void wait(void) { __asm__ volatile("wfi" ::: "memory"); }
static void checkpoint(uint64_t value)
{
    register uint64_t x0 __asm__("x0") = value;
    __asm__ volatile("hvc #0x81" : "+r"(x0)::"memory");
}

static void address(uint64_t base, unsigned offset, const volatile void *pointer)
{
    uint64_t value = (uintptr_t)pointer;
    write_reg(base, offset, (uint32_t)value);
    write_reg(base, offset + 4, (uint32_t)(value >> 32));
}
static bool queue(uint64_t base, unsigned id, struct queue *q)
{
    write_reg(base, 0x30, id);
    if (read_reg(base, 0x34) < QUEUE) { return false; }
    write_reg(base, 0x38, QUEUE);
    address(base, 0x80, q->desc);
    address(base, 0x90, &q->avail);
    address(base, 0xa0, &q->used);
    write_reg(base, 0x44, 1);
    return read_reg(base, 0x44) == 1;
}
static bool begin(uint64_t base, unsigned id)
{
    if (read_reg(base, 0) != 0x74726976 || read_reg(base, 4) != 2 || read_reg(base, 8) != id) { return false; }
    write_reg(base, 0x70, 0);
    write_reg(base, 0x70, 3);
    write_reg(base, 0x14, 1);
    if (!(read_reg(base, 0x10) & 1)) { return false; }
    write_reg(base, 0x24, 1);
    write_reg(base, 0x20, 1);
    write_reg(base, 0x24, 0);
    write_reg(base, 0x20, id == 2 ? 1u << 9 : 0);
    write_reg(base, 0x70, 11);
    return (read_reg(base, 0x70) & 8) != 0;
}
static void submit(uint64_t base, unsigned id, struct queue *q)
{
    unsigned at = q->avail.index;
    q->avail.items[at % QUEUE] = 0;
    barrier();
    q->avail.index = (uint16_t)(at + 1);
    barrier();
    write_reg(base, 0x50, id);
}
static void complete(const struct queue *q)
{
    while (q->used.index != q->avail.index) { wait(); }
    barrier();
}
static bool blk(unsigned op)
{
    request.op = op;
    status = 0xff;
    block.desc[0] = (struct item){(uintptr_t)&request, 16, NEXT, op == 4 ? 2 : 1};
    block.desc[1] = (struct item){(uintptr_t)sector, 512, NEXT | (op == 0 ? WRITE : 0), 2};
    block.desc[2] = (struct item){(uintptr_t)&status, 1, WRITE, 0};
    submit(HV_BLK, 0, &block);
    complete(&block);
    return status == 0;
}
static void text(const char *data)
{
    unsigned n = 0;
    while (*data && n < sizeof(output)) { output[n++] = (unsigned char)*data++; }
    tx.desc[0] = (struct item){(uintptr_t)output, n, 0, 0};
    submit(HV_CONSOLE, 1, &tx);
    complete(&tx);
}
static void counter(void)
{
    const char digits[] = "0123456789abcdef";
    char line[] = "sector=00\n";
    line[7] = digits[sector[0] >> 4];
    line[8] = digits[sector[0] & 15];
    text(line);
}
static bool same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

void guest_irq(void)
{
    uint32_t id = read_reg(HV_GICC, 12);
    if (id == HV_IRQ_TIMER) {
        __asm__ volatile("msr cntv_ctl_el0,xzr" ::: "memory");
        ++timer_seen;
    }
    if (id == 7) { ++sgi_seen; }
    if (id == 11) {
        uint64_t affinity;
        __asm__ volatile("mrs %0,mpidr_el1" : "=r"(affinity));
        unsigned cpu = affinity & 255;
        if (cpu > 0 && cpu < HV_MAX_VCPUS) { __atomic_store_n(&four_sgi[cpu], 1, __ATOMIC_RELEASE); }
    }
    if (id == HV_IRQ_NET) {
        write_reg(HV_NET, 0x64, read_reg(HV_NET, 0x60));
        ++network_seen;
    }
    if ((id & 1023) < 64) { write_reg(HV_GICC, 16, id); }
}

static int64_t psci(uint64_t fn, uint64_t affinity, uint64_t entry, uint64_t context)
{
    register uint64_t x0 __asm__("x0") = fn;
    register uint64_t x1 __asm__("x1") = affinity;
    register uint64_t x2 __asm__("x2") = entry;
    register uint64_t x3 __asm__("x3") = context;
    __asm__ volatile("hvc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return (int64_t)x0;
}

void guest_secondary(uint64_t context)
{
    uint64_t mpidr;
    __asm__ volatile("mrs %0,mpidr_el1" : "=r"(mpidr));
    unsigned cpu = mpidr & 255;
    if (cpu > 0 && cpu < HV_MAX_VCPUS && context == 0x4f555200 + cpu) {
        write_reg(HV_GICC, 4, 0xff);
        write_reg(HV_GICC, 0, 1);
        __asm__ volatile("msr daifclr,#2" ::: "memory");
        __atomic_store_n(&four_ready[cpu], 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&four_sgi[cpu], __ATOMIC_ACQUIRE)) { wait(); }
        (void)psci(0x84000002, 0, 0, 0);
        for (;;) { wait(); }
    }
    if (context == 0x534d5031ULL) {
        if ((mpidr & 255) == 1) { __atomic_store_n(&secondary_ready, 1, __ATOMIC_RELEASE); }
        for (unsigned i = 0; i < 500; ++i) {
            while (__atomic_load_n(&smp_turn, __ATOMIC_ACQUIRE) != 1) {}
            __atomic_store_n(&smp_count, __atomic_load_n(&smp_count, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
            __atomic_store_n(&smp_turn, 2, __ATOMIC_RELEASE);
        }
        (void)psci(0x84000002, 0, 0, 0);
        for (;;) { wait(); }
    }
    write_reg(HV_GICC, 4, 0xff);
    write_reg(HV_GICC, 0, 1);
    secondary_ready = (mpidr & 255) == 1 && context == 0x1234 ? 1 : 2;
    __asm__ volatile("msr daifclr,#2" ::: "memory");
    while (!sgi_seen) { wait(); }
    (void)psci(0x84000002, 0, 0, 0);
    for (;;) { wait(); }
}

/* What an OS does around stopping a CPU: turn the physical timer off, which
 * this machine does not have, and withdraw an SGI that is still pending. */
static bool cpu_cleanup(void)
{
    const uint32_t id = 5, bit = 1u << id, offset = id & ~3u, from_peer = 2u << (8 * (id & 3));
    __asm__ volatile("msr cntp_ctl_el0,xzr" ::: "memory");
    write_reg(HV_GICD, 0x180, bit);
    write_reg(HV_GICD, 0xf20 + offset, from_peer);
    bool pending = read_reg(HV_GICD, 0xf10 + offset) == from_peer && (read_reg(HV_GICD, 0x200) & bit);
    write_reg(HV_GICD, 0xf10 + offset, from_peer);
    bool withdrawn = !read_reg(HV_GICD, 0xf20 + offset) && !(read_reg(HV_GICD, 0x200) & bit);
    write_reg(HV_GICD, 0x100, bit);
    return pending && withdrawn;
}

static bool start_secondary(void)
{
    secondary_ready = sgi_seen = 0;
    write_reg(HV_GICD, 0, 1);
    uint64_t entry = (uintptr_t)guest_secondary_start;
    if (psci(0xc4000003, 2, entry, 0) != -2 || psci(0xc4000003, 1, entry, 0x1234) != 0) {
        text("FAIL: guest PSCI CPU_ON\n");
        return false;
    }
    while (!secondary_ready) { wait(); }
    return psci(0xc4000003, 1, entry, 0) == -4 && secondary_ready == 1;
}
static void release_secondary(void)
{
    write_reg(HV_GICD, 0xf00, 2u << 16 | 7);
    while (psci(0x84000004, 1, 0, 0) == 0) { wait(); }
    text(
        secondary_ready == 1 && sgi_seen == 1 ? "PASS: guest CPU_ON, distinct affinity, and targeted SGI.\n"
                                              : "FAIL: guest secondary state\n");
}
static GV_SMALL void four_cpus(bool release)
{
    if (release) {
        bool delivered = true;
        write_reg(HV_GICD, 0xf00, (1u << 24) | 11);
        for (unsigned cpu = 1; cpu < HV_MAX_VCPUS; ++cpu) {
            while (psci(0x84000004, cpu, 0, 0) == 0) { wait(); }
            delivered &= __atomic_load_n(&four_sgi[cpu], __ATOMIC_ACQUIRE) != 0;
        }
        text(delivered ? "PASS: all secondary vCPUs handled SGIs and stopped.\n" : "FAIL: four-vCPU SGI delivery.\n");
        return;
    }
    write_reg(HV_GICD, 0, 1);
    uint64_t entry = (uintptr_t)guest_secondary_start;
    if (((read_reg(HV_GICD, 4) >> 5) & 7) != HV_MAX_VCPUS - 1 || psci(0xc4000003, HV_MAX_VCPUS, entry, 0) != -2) {
        text("FAIL: four-vCPU topology.\n");
        return;
    }
    for (unsigned cpu = 1; cpu < HV_MAX_VCPUS; ++cpu) {
        __atomic_store_n(&four_ready[cpu], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&four_sgi[cpu], 0, __ATOMIC_RELAXED);
        if (psci(0xc4000003, cpu, entry, 0x4f555200 + cpu) || psci(0xc4000003, cpu, entry, 0) != -4) {
            text("FAIL: four-vCPU CPU_ON.\n");
            return;
        }
    }
    for (unsigned cpu = 1; cpu < HV_MAX_VCPUS; ++cpu) {
        while (!__atomic_load_n(&four_ready[cpu], __ATOMIC_ACQUIRE)) { wait(); }
    }
    text("PASS: four vCPUs online with distinct affinities.\n");
}
static void timer(void)
{
    uint64_t hz, now;
    __asm__ volatile("mrs %0,cntfrq_el0; mrs %1,cntvct_el0" : "=r"(hz), "=r"(now));
    write_reg(HV_GICD, 0, 1);
    write_reg(HV_GICD, 0x100, 1u << HV_IRQ_TIMER);
    volatile uint8_t *priority = (void *)(uintptr_t)(HV_GICD + 0x400 + HV_IRQ_TIMER);
    *priority = 0x80;
    if (*priority != 0x80) {
        text("FAIL: guest GIC byte priority\n");
        return;
    }
    write_reg(HV_GICC, 4, 0xf0);
    write_reg(HV_GICC, 0, 1);
    timer_seen = 0;
    now += hz / 100;
    __asm__ volatile("msr cntv_cval_el0,%0; msr cntv_ctl_el0,%1; msr daifclr,#2" ::"r"(now), "r"(1ULL) : "memory");
    while (!timer_seen) { wait(); }
    text("virtual timer IRQ delivered\n");
}

static bool network_test(bool initiate)
{
    static uint8_t buffer[12 + 600];
    if (!begin(HV_NET, 1) || !queue(HV_NET, 0, &net_rx) || !queue(HV_NET, 1, &net_tx)) { return false; }
    write_reg(HV_NET, 0x70, 15);
    text("guest net ready\n");
    write_reg(HV_GICD, 0, 1);
    write_reg(HV_GICD, 0x104, 1u << (HV_IRQ_NET - 32));
    write_reg(HV_GICC, 4, 0xf0);
    write_reg(HV_GICC, 0, 1);
    __asm__ volatile("msr daifclr,#2" ::: "memory");
    net_tx.desc[0] = (struct item){(uintptr_t)buffer, 12, NEXT, 1};
    net_tx.desc[1] = (struct item){(uintptr_t)(buffer + 12), 600, 0, 0};
    if (initiate) {
        for (unsigned i = 0; i < 600; ++i) { buffer[12 + i] = (uint8_t)(i * 31u + 7); }
        submit(HV_NET, 1, &net_tx);
        complete(&net_tx);
    }
    net_rx.desc[0] = (struct item){(uintptr_t)buffer, sizeof(buffer), WRITE | NEXT, 1};
    net_rx.desc[0].bytes = 28;
    net_rx.desc[1] = (struct item){(uintptr_t)(buffer + 28), sizeof(buffer) - 28, WRITE, 0};
    submit(HV_NET, 0, &net_rx);
    complete(&net_rx);
    if (net_rx.used.items[0].bytes != sizeof(buffer)) { return false; }
    for (unsigned i = 0; i < 600; ++i) {
        uint8_t expected = (uint8_t)(i * 31u + 7);
        if (initiate && !i) { expected ^= 0x42; }
        if (buffer[12 + i] != expected) { return false; }
    }
    if (!initiate) {
        buffer[12] ^= 0x42;
        submit(HV_NET, 1, &net_tx);
        complete(&net_tx);
    }
    while (!network_seen) { wait(); }
    return true;
}
static GV_SMALL void cpusmp_test(void)
{
    secondary_ready = 0;
    __atomic_store_n(&smp_turn, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&smp_count, 0, __ATOMIC_RELEASE);
    uint64_t entry = (uintptr_t)guest_secondary_start;
    if (psci(0xc4000003, 1, entry, 0x534d5031ULL) != 0) {
        text("FAIL: guest true SMP ping-pong.\n");
        return;
    }
    while (!__atomic_load_n(&secondary_ready, __ATOMIC_ACQUIRE)) {}
    uint64_t hz, t0, t1;
    __asm__ volatile("mrs %0,cntfrq_el0; mrs %1,cntvct_el0" : "=r"(hz), "=r"(t0));
    for (unsigned i = 0; i < 500; ++i) {
        __atomic_store_n(&smp_turn, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&smp_turn, __ATOMIC_ACQUIRE) != 2) {}
    }
    __asm__ volatile("mrs %0,cntvct_el0" : "=r"(t1));
    while (psci(0x84000004, 1, 0, 0) == 0) { wait(); }
    uint64_t elapsed_ms = ((t1 - t0) * 1000) / hz, done = __atomic_load_n(&smp_count, __ATOMIC_ACQUIRE);
    const char *tmpl = "smp ms=0000 n=0000\n";
    char msg[20];
    for (unsigned i = 0; i < 20; ++i) { msg[i] = tmpl[i]; }
    uint64_t v = elapsed_ms;
    for (int i = 3; i >= 0; --i, v /= 10) { msg[7 + i] = (char)('0' + (v % 10)); }
    v = done;
    for (int i = 3; i >= 0; --i, v /= 10) { msg[14 + i] = (char)('0' + (v % 10)); }
    text(msg);
    bool ok = done == 500 && elapsed_ms < 500;
    text(ok ? "PASS: guest true SMP ping-pong.\n" : "FAIL: guest true SMP ping-pong.\n");
}

static GV_SMALL void gv_memcpy(void *dst, const void *src, unsigned n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    for (unsigned i = 0; i < n; ++i) { d[i] = s[i]; }
}
static GV_SMALL void gv_memset(void *dst, uint8_t v, unsigned n)
{
    uint8_t *d = dst;
    for (unsigned i = 0; i < n; ++i) { d[i] = v; }
}
static GV_SMALL bool gv_memeq(const void *a, const void *b, unsigned n)
{
    const uint8_t *x = a, *y = b;
    for (unsigned i = 0; i < n; ++i) {
        if (x[i] != y[i]) { return false; }
    }
    return true;
}
static uint16_t gv_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static uint32_t gv_be32(const uint8_t *p)
{ return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void gv_put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void gv_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static GV_SMALL uint16_t gv_cksum(const uint8_t *data, unsigned len, uint32_t seed)
{
    uint32_t sum = seed;
    unsigned i = 0;
    for (; i + 1 < len; i += 2) { sum += gv_be16(data + i); }
    if (i < len) { sum += (uint32_t)data[i] << 8; }
    while (sum >> 16) { sum = (sum & 0xffffu) + (sum >> 16); }
    return (uint16_t)(~sum & 0xffffu);
}

static GV_SMALL uint16_t gv_l4_cksum(const uint8_t *ip, const uint8_t *l4, unsigned l4_len, uint8_t proto)
{
    uint32_t sum = gv_be16(ip + 12) + gv_be16(ip + 14) + gv_be16(ip + 16) + gv_be16(ip + 18) + proto + l4_len;
    return gv_cksum(l4, l4_len, sum);
}

static bool parse_u16_arg(const char *s, uint16_t *out)
{
    if (!*s) { return false; }
    unsigned v = 0;
    for (; *s && *s != ' '; ++s) {
        if (*s < '0' || *s > '9') { return false; }
        v = v * 10 + (unsigned)(*s - '0');
        if (v > 65535) { return false; }
    }
    *out = (uint16_t)v;
    return v != 0;
}

static bool parse_ipv4_arg(const char *s, uint8_t out[4])
{
    for (unsigned octet = 0; octet < 4; ++octet) {
        if (*s < '0' || *s > '9') { return false; }
        unsigned v = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10 + (unsigned)(*s++ - '0');
            if (v > 255) { return false; }
        }
        out[octet] = (uint8_t)v;
        if (octet < 3 && *s++ != '.') { return false; }
    }
    return !*s || *s == ' ';
}

static const char *next_arg(const char *s)
{
    while (*s && *s != ' ') { ++s; }
    while (*s == ' ') { ++s; }
    return s;
}

static void nat_rx_post(unsigned desc_id)
{
    net_rx.desc[desc_id] = (struct item){(uintptr_t)NAT_RX_BUFS[desc_id], 12 + HV_FRAME_MAX, WRITE, 0};
    unsigned at = net_rx.avail.index;
    net_rx.avail.items[at % QUEUE] = (uint16_t)desc_id;
    barrier();
    net_rx.avail.index = (uint16_t)(at + 1);
    barrier();
    write_reg(HV_NET, 0x50, 0);
}

static bool nat_init_nic(void)
{
    gv_memset(&net_rx, 0, sizeof(net_rx));
    gv_memset(&net_tx, 0, sizeof(net_tx));
    nat_rx_seen = 0;
    if (!begin(HV_NET, 1) || !queue(HV_NET, 0, &net_rx) || !queue(HV_NET, 1, &net_tx)) { return false; }
    write_reg(HV_NET, 0x70, 15);
    write_reg(HV_GICD, 0, 1);
    write_reg(HV_GICD, 0x104, 1u << (HV_IRQ_NET - 32));
    write_reg(HV_GICC, 4, 0xf0);
    write_reg(HV_GICC, 0, 1);
    __asm__ volatile("msr daifclr,#2" ::: "memory");
    for (unsigned i = 0; i < NAT_RX_SLOTS; ++i) { nat_rx_post(i); }
    return true;
}

static void nat_tx_send(const uint8_t *frame, unsigned len)
{
    gv_memset(NAT_TX_BUF, 0, 12);
    gv_memcpy(NAT_TX_BUF + 12, frame, len);
    net_tx.desc[0] = (struct item){(uintptr_t)NAT_TX_BUF, 12 + len, 0, 0};
    submit(HV_NET, 1, &net_tx);
    complete(&net_tx);
}

static bool nat_wait_rx(uint8_t *out, unsigned *out_len, unsigned timeout_ms)
{
    uint64_t hz, now;
    __asm__ volatile("mrs %0,cntfrq_el0; mrs %1,cntvct_el0" : "=r"(hz), "=r"(now));
    uint64_t limit = now + (hz * timeout_ms) / 1000;
    for (;;) {
        barrier();
        if (net_rx.used.index != nat_rx_seen) {
            uint16_t slot = nat_rx_seen % QUEUE;
            unsigned id = net_rx.used.items[slot].id, len = net_rx.used.items[slot].bytes;
            ++nat_rx_seen;
            barrier();
            if (id < NAT_RX_SLOTS && len >= 12 + 14 && len <= 12 + HV_FRAME_MAX) {
                unsigned copy = len - 12;
                gv_memcpy(out, NAT_RX_BUFS[id] + 12, copy);
                *out_len = copy;
                nat_rx_post(id);
                return true;
            }
            if (id < NAT_RX_SLOTS) { nat_rx_post(id); }
        }
        __asm__ volatile("mrs %0,cntvct_el0" : "=r"(now));
        if ((int64_t)(now - limit) >= 0) { return false; }
        wait();
    }
}

static void build_eth_ipv4(
    uint8_t *frame, const uint8_t dst_mac[6], const uint8_t src_mac[6], const uint8_t src_ip[4],
    const uint8_t dst_ip[4], uint8_t proto, unsigned l4_len)
{
    gv_memcpy(frame, dst_mac, 6);
    gv_memcpy(frame + 6, src_mac, 6);
    gv_put16(frame + 12, 0x0800);
    uint8_t *ip = frame + 14;
    gv_memset(ip, 0, 20);
    ip[0] = 0x45;
    gv_put16(ip + 2, (uint16_t)(20 + l4_len));
    ip[4] = 0x12;
    ip[8] = 64;
    ip[9] = proto;
    gv_memcpy(ip + 12, src_ip, 4);
    gv_memcpy(ip + 16, dst_ip, 4);
    gv_put16(ip + 10, gv_cksum(ip, 20, 0));
}

static void nat_send_udp(
    const uint8_t dst_mac[6], const uint8_t src_mac[6], const uint8_t src_ip[4], const uint8_t dst_ip[4],
    uint16_t sport, uint16_t dport, const uint8_t *data, unsigned data_len)
{
    uint8_t *pkt = NAT_SCRATCH_PKT;
    build_eth_ipv4(pkt, dst_mac, src_mac, src_ip, dst_ip, 17, 8 + data_len);
    uint8_t *udp = pkt + 34;
    gv_put16(udp, sport);
    gv_put16(udp + 2, dport);
    gv_put16(udp + 4, (uint16_t)(8 + data_len));
    gv_put16(udp + 6, 0);
    if (data_len && data != udp + 8) { gv_memcpy(udp + 8, data, data_len); }
    uint16_t sum = gv_l4_cksum(pkt + 14, udp, 8 + data_len, 17);
    gv_put16(udp + 6, sum ? sum : 0xffffu);
    nat_tx_send(pkt, 42 + data_len);
}

static bool nat_wait_ip(
    uint8_t proto, const uint8_t *src_ip, uint16_t sport, uint16_t dport, unsigned min_len, unsigned *rx_len,
    unsigned tries, unsigned ms)
{
    uint8_t *rx = NAT_SCRATCH_RX;
    for (unsigned t = 0; t < tries; ++t) {
        if (!nat_wait_rx(rx, rx_len, ms)) { return false; }
        if (*rx_len < min_len || gv_be16(rx + 12) != 0x0800 || rx[23] != proto) { continue; }
        if (src_ip && !gv_memeq(rx + 26, src_ip, 4)) { continue; }
        if (sport && gv_be16(rx + 34) != sport) { continue; }
        if (dport && gv_be16(rx + 36) != dport) { continue; }
        return true;
    }
    return false;
}

static bool nat_dhcp(const uint8_t my_mac[6], uint8_t my_ip[4], uint8_t gw_ip[4], uint8_t gw_mac[6])
{
    uint8_t *pkt = NAT_SCRATCH_PKT, *rx = NAT_SCRATCH_RX;
    const uint8_t bcast[6] = {255, 255, 255, 255, 255, 255}, zero[4] = {0}, all255[4] = {255, 255, 255, 255},
                  srv[4] = {10, 77, 0, 1};
    uint8_t req_ip[4] = {0};
    for (unsigned step = 0; step < 2; ++step) {
        gv_memset(pkt, 0, 300);
        uint8_t *dhcp = pkt + 42;
        dhcp[0] = 1;
        dhcp[1] = 1;
        dhcp[2] = 6;
        gv_put32(dhcp + 4, 0x11223344u);
        gv_put16(dhcp + 10, 0x8000u);
        gv_memcpy(dhcp + 28, my_mac, 6);
        dhcp[236] = 99;
        dhcp[237] = 130;
        dhcp[238] = 83;
        dhcp[239] = 99;
        unsigned o = 240;
        dhcp[o++] = 53;
        dhcp[o++] = 1;
        dhcp[o++] = step ? 3 : 1;
        if (step) {
            dhcp[o++] = 50;
            dhcp[o++] = 4;
            gv_memcpy(dhcp + o, req_ip, 4);
            o += 4;
            dhcp[o++] = 54;
            dhcp[o++] = 4;
            gv_memcpy(dhcp + o, srv, 4);
            o += 4;
        }
        dhcp[o] = 255;
        nat_send_udp(bcast, my_mac, zero, all255, 68, 67, dhcp, 250);
        unsigned rx_len = 0;
        bool got = false;
        for (unsigned i = 0; !got && i < 16; ++i) {
            if (!nat_wait_ip(17, NULL, 67, 68, 42 + 244, &rx_len, 1, 1000)) { break; }
            if (gv_be32(rx + 46) != 0x11223344u) { continue; }
            const uint8_t *opts = rx + 42 + 240;
            for (unsigned p = 0; 42 + 240 + p + 2 < rx_len && opts[p] != 255;) {
                uint8_t c = opts[p], l = opts[p + 1];
                if (!c) {
                    ++p;
                    continue;
                }
                if (42 + 240 + p + 2 + l > rx_len) { break; }
                if (c == 53 && l == 1 && opts[p + 2] == (step ? 5 : 2)) {
                    gv_memcpy(gw_mac, rx + 6, 6);
                    gv_memcpy(req_ip, rx + 42 + 16, 4);
                    got = true;
                    break;
                }
                p += 2 + l;
            }
        }
        if (!got) { return false; }
    }
    gv_memcpy(my_ip, req_ip, 4);
    gv_memcpy(gw_ip, srv, 4);
    return my_ip[0] == 10 && my_ip[1] == 77 && my_ip[2] == 0 && my_ip[3] >= 10;
}

static bool
nat_arp_icmp_gw(const uint8_t my_mac[6], const uint8_t my_ip[4], const uint8_t gw_ip[4], const uint8_t gw_mac[6])
{
    uint8_t *pkt = NAT_SCRATCH_PKT, *rx = NAT_SCRATCH_RX;
    const uint8_t bcast[6] = {255, 255, 255, 255, 255, 255};
    gv_memset(pkt, 0, 42);
    gv_memcpy(pkt, bcast, 6);
    gv_memcpy(pkt + 6, my_mac, 6);
    gv_put16(pkt + 12, 0x0806);
    gv_put16(pkt + 14, 1);
    gv_put16(pkt + 16, 0x0800);
    pkt[18] = 6;
    pkt[19] = 4;
    gv_put16(pkt + 20, 1);
    gv_memcpy(pkt + 22, my_mac, 6);
    gv_memcpy(pkt + 28, my_ip, 4);
    gv_memcpy(pkt + 38, gw_ip, 4);
    nat_tx_send(pkt, 42);
    bool arp_ok = false;
    for (unsigned t = 0; !arp_ok && t < 8; ++t) {
        unsigned n = 0;
        if (!nat_wait_rx(rx, &n, 1000)) { break; }
        arp_ok = n >= 42 && gv_be16(rx + 12) == 0x0806 && gv_be16(rx + 20) == 2 && gv_memeq(rx + 28, gw_ip, 4) &&
            gv_memeq(rx + 22, gw_mac, 6);
    }
    if (!arp_ok) { return false; }
    build_eth_ipv4(pkt, gw_mac, my_mac, my_ip, gw_ip, 1, 16);
    uint8_t *icmp = pkt + 34;
    gv_memset(icmp, 0, 16);
    icmp[0] = 8;
    gv_put16(icmp + 4, 0x4201u);
    gv_put16(icmp + 6, 1);
    gv_memcpy(icmp + 8, "ourhv-gw", 8);
    gv_put16(icmp + 2, gv_cksum(icmp, 16, 0));
    nat_tx_send(pkt, 50);
    unsigned n = 0;
    return nat_wait_ip(1, gw_ip, 0, 0, 50, &n, 8, 1000) && rx[34] == 0 && gv_be16(rx + 38) == 0x4201u &&
        gv_memeq(rx + 42, "ourhv-gw", 8);
}

static bool nat_udp_echo(
    const uint8_t my_mac[6], const uint8_t my_ip[4], const uint8_t gw_mac[6], const uint8_t ext_ip[4], uint16_t dport)
{
    uint8_t *rx = NAT_SCRATCH_RX;
    const uint8_t payload[13] = "ourhv-nat-udp";
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        nat_send_udp(gw_mac, my_mac, my_ip, ext_ip, 41000, dport, payload, sizeof(payload));
        unsigned n = 0;
        for (unsigned t = 0; t < 8; ++t) {
            if (!nat_wait_ip(17, ext_ip, dport, 41000, 42 + sizeof(payload), &n, 1, 1500)) { break; }
            if (gv_be16(rx + 40) && gv_l4_cksum(rx + 14, rx + 34, gv_be16(rx + 38), 17)) { return false; }
            if (gv_be16(rx + 38) == 8 + sizeof(payload) && gv_memeq(rx + 42, payload, sizeof(payload))) { return true; }
        }
    }
    return false;
}

static void nat_send_tcp(
    const uint8_t gw_mac[6], const uint8_t my_mac[6], const uint8_t my_ip[4], const uint8_t ext_ip[4], uint16_t dport,
    uint32_t seq, uint32_t ack, uint8_t flags, const uint8_t *data, unsigned data_len)
{
    uint8_t *pkt = NAT_SCRATCH_PKT;
    build_eth_ipv4(pkt, gw_mac, my_mac, my_ip, ext_ip, 6, 20 + data_len);
    uint8_t *tcp = pkt + 34;
    gv_memset(tcp, 0, 20);
    gv_put16(tcp, 42000);
    gv_put16(tcp + 2, dport);
    gv_put32(tcp + 4, seq);
    gv_put32(tcp + 8, ack);
    tcp[12] = 5u << 4;
    tcp[13] = flags;
    gv_put16(tcp + 14, 4096);
    if (data_len) { gv_memcpy(tcp + 20, data, data_len); }
    gv_put16(tcp + 16, gv_l4_cksum(pkt + 14, tcp, 20 + data_len, 6));
    nat_tx_send(pkt, 54 + data_len);
}

static bool nat_tcp_echo(
    const uint8_t my_mac[6], const uint8_t my_ip[4], const uint8_t gw_mac[6], const uint8_t ext_ip[4], uint16_t dport)
{
    uint8_t *rx = NAT_SCRATCH_RX;
    const uint8_t payload[13] = "ourhv-nat-tcp";
    uint32_t my_seq = 0x1000u, srv_seq = 0;
    bool syn_ack = false;
    for (unsigned attempt = 0; !syn_ack && attempt < 2; ++attempt) {
        nat_send_tcp(gw_mac, my_mac, my_ip, ext_ip, dport, my_seq, 0, 0x02, NULL, 0);
        unsigned n = 0;
        for (unsigned t = 0; !syn_ack && t < 12; ++t) {
            if (!nat_wait_ip(6, ext_ip, dport, 42000, 54, &n, 1, 1500)) { break; }
            unsigned ip_len = gv_be16(rx + 16);
            if (ip_len < 40 || 14 + ip_len > n || gv_l4_cksum(rx + 14, rx + 34, ip_len - 20, 6)) { continue; }
            if ((rx[47] & 0x12) == 0x12 && gv_be32(rx + 42) == my_seq + 1) {
                srv_seq = gv_be32(rx + 38) + 1;
                ++my_seq;
                syn_ack = true;
            }
        }
    }
    if (!syn_ack) { return false; }
    nat_send_tcp(gw_mac, my_mac, my_ip, ext_ip, dport, my_seq, srv_seq, 0x18, payload, sizeof(payload));
    my_seq += sizeof(payload);
    for (unsigned t = 0; t < 24; ++t) {
        unsigned n = 0;
        if (!nat_wait_ip(6, ext_ip, dport, 42000, 54, &n, 1, 1500)) { break; }
        unsigned ip_len = gv_be16(rx + 16), hdr = ((rx[46] >> 4) & 15u) * 4u;
        if (ip_len < 20 + hdr || 14 + ip_len > n || gv_l4_cksum(rx + 14, rx + 34, ip_len - 20, 6)) { continue; }
        unsigned dlen = ip_len - 20 - hdr;
        if (dlen == sizeof(payload) && gv_memeq(rx + 34 + hdr, payload, sizeof(payload))) {
            nat_send_tcp(gw_mac, my_mac, my_ip, ext_ip, dport, my_seq, gv_be32(rx + 38) + dlen, 0x11, NULL, 0);
            return true;
        }
    }
    return false;
}

static GV_SMALL void nat_test_cmd(const char *args)
{
    uint8_t ext_ip[4], my_ip[4], gw_ip[4], gw_mac[6];
    uint16_t udp_port = 0, tcp_port = 0;
    const uint8_t my_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    const char *p = next_arg(args);
    if (!parse_ipv4_arg(p, ext_ip) || !parse_u16_arg((p = next_arg(p)), &udp_port) ||
        !parse_u16_arg(next_arg(p), &tcp_port) || !nat_init_nic()) {
        text("FAIL: nat args\n");
        return;
    }
    bool ok = nat_dhcp(my_mac, my_ip, gw_ip, gw_mac) && nat_arp_icmp_gw(my_mac, my_ip, gw_ip, gw_mac) &&
        nat_udp_echo(my_mac, my_ip, gw_mac, ext_ip, udp_port) && nat_tcp_echo(my_mac, my_ip, gw_mac, ext_ip, tcp_port);
    text(ok ? "PASS: guest NAT DHCP, ICMP, UDP and TCP.\n" : "FAIL: guest NAT.\n");
}

static GV_SMALL void nattcp_cmd(const char *args)
{
    uint8_t peer[4], ip[4], gw[4], mac[6];
    uint16_t port;
    const uint8_t local[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    const char *address = next_arg(args);
    bool ok = parse_ipv4_arg(address, peer) && parse_u16_arg(next_arg(address), &port) && nat_init_nic() &&
        nat_dhcp(local, ip, gw, mac) && nat_arp_icmp_gw(local, ip, gw, mac) && nat_tcp_echo(local, ip, mac, peer, port);
    text(ok ? "PASS: managed guest service echo.\n" : "FAIL: managed guest service echo.\n");
}

static GV_SMALL void natpeer_cmd(const char *args)
{
    const char *p = next_arg(args);
    bool listener = same(p, "listen");
    uint8_t my_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, (uint8_t)(listener ? 0x61 : 0x60)};
    uint8_t my_ip[4], gw_ip[4], gw_mac[6], peer_ip[4];
    if ((!listener && !parse_ipv4_arg(p, peer_ip)) || !nat_init_nic() || !nat_dhcp(my_mac, my_ip, gw_ip, gw_mac)) {
        text("FAIL: natpeer init\n");
        return;
    }
    text("guest natpeer ready\n");
    uint8_t *rx = NAT_SCRATCH_RX;
    unsigned n = 0;
    if (listener) {
        if (nat_wait_ip(17, NULL, 0, 43001, 42 + 8, &n, 32, 1500) && gv_memeq(rx + 42, "peer-req", 8)) {
            nat_send_udp(gw_mac, my_mac, my_ip, rx + 26, 43001, gv_be16(rx + 34), (const uint8_t *)"peer-ack", 8);
            text("PASS: guest NAT peer UDP.\n");
            return;
        }
        text("FAIL: natpeer timeout\n");
        return;
    }
    nat_send_udp(gw_mac, my_mac, my_ip, peer_ip, 43000, 43001, (const uint8_t *)"peer-req", 8);
    text(
        nat_wait_ip(17, peer_ip, 0, 43000, 42 + 8, &n, 32, 1500) && gv_memeq(rx + 42, "peer-ack", 8)
            ? "PASS: guest NAT peer UDP.\n"
            : "FAIL: natpeer timeout\n");
}

static bool has_prefix(const char *line, const char *prefix)
{
    while (*prefix) {
        if (*line++ != *prefix++) { return false; }
    }
    return *line == 0 || *line == ' ';
}

static bool instruction(const char *line, bool disk)
{
    if (same(line, "quit")) {
        (void)psci(0x84000008, 0, 0, 0);
        return false;
    }
    if (same(line, "irq")) {
        timer();
        return true;
    }
    bool peer = same(line, "netpeer");
    if (peer || same(line, "net")) {
        text(network_test(peer) ? "PASS: guest VirtIO-net chains and IRQ.\n" : "FAIL: guest VirtIO-net.\n");
        return true;
    }
    if (same(line, "smp")) {
        if (!cpu_cleanup()) {
            text("FAIL: guest CPU cleanup\n");
        } else if (start_secondary()) {
            release_secondary();
        }
        return true;
    }
    if (same(line, "cpulimit")) {
        int64_t rc = psci(0xc4000003, 1, (uintptr_t)guest_secondary_start, 0);
        text(rc == -2 ? "PASS: guest CPU quota.\n" : "FAIL: guest CPU quota.\n");
        return true;
    }
    if (same(line, "cpusmp")) {
        cpusmp_test();
        return true;
    }
    if (has_prefix(line, "nat")) {
        nat_test_cmd(line);
        return true;
    }
    if (has_prefix(line, "nattcp")) {
        nattcp_cmd(line);
        return true;
    }
    if (has_prefix(line, "natpeer")) {
        natpeer_cmd(line);
        return true;
    }
    if (same(line, "hold")) {
        if (start_secondary()) { text("guest secondary online\n"); }
        return true;
    }
    if (same(line, "release")) {
        release_secondary();
        return true;
    }
    if (same(line, "hold4") || same(line, "release4")) {
        four_cpus(line[0] == 'r');
        return true;
    }
    if (same(line, "save")) {
        text("guest checkpoint ready\n");
        if (!guest_fp_checkpoint()) {
            text("FAIL: guest FP/SIMD checkpoint state.\n");
            return true;
        }
        text("PASS: guest FP/SIMD checkpoint state.\n");
        text("guest resumed\n");
        return true;
    }
    if (same(line, "fill") || same(line, "verify") || same(line, "refill")) {
        bool read = same(line, "verify"), uncommitted = same(line, "refill");
        bool ok = disk;
        for (unsigned i = 769; ok && i > 0; --i) {
            request.sector = i;
            unsigned char expected = (unsigned char)(i ^ (i >> 8));
            if (read) {
                ok = blk(0) && sector[0] == expected;
            } else {
                sector[0] = expected + (unsigned char)uncommitted;
                ok = blk(1);
            }
        }
        request.sector = 0;
        if (ok && !read && !uncommitted) { ok = blk(4); }
        text(ok ? "PASS: 769 overlay sectors.\n" : "FAIL: overlay sectors.\n");
        return true;
    }
    bool volatile_write = same(line, "incvolatile");
    bool change = volatile_write || same(line, "inc");
    if (change || same(line, "read")) {
        if (!disk || !blk(0)) {
            text("disk read failed\n");
            return true;
        }
        if (change) {
            ++sector[0];
            if (!blk(1) || (!volatile_write && !blk(4))) {
                text("disk write failed\n");
                return true;
            }
        }
        counter();
    } else {
        text("read | inc | irq | smp | hold | release | save | quit\n");
    }
    return true;
}
uint64_t guest_main(uint64_t mode)
{
    if (mode == 1) {
        for (;;) { __asm__ volatile("nop"); }
    }
    if (mode == 2) {
        volatile uint64_t *word = (volatile uint64_t *)(uintptr_t)0x16000;
        *word = 42;
        checkpoint(*word);
        return *word;
    }
    if (!begin(HV_CONSOLE, 3) || !queue(HV_CONSOLE, 0, &rx) || !queue(HV_CONSOLE, 1, &tx)) { return 1; }
    write_reg(HV_CONSOLE, 0x70, 15);
    bool disk = begin(HV_BLK, 2) && queue(HV_BLK, 0, &block);
    if (disk) { write_reg(HV_BLK, 0x70, 15); }
    text("OurOS guest shell\n");
    char line[64];
    unsigned used = 0;
    for (;;) {
        rx.desc[0] = (struct item){(uintptr_t)input, sizeof(input), WRITE, 0};
        submit(HV_CONSOLE, 0, &rx);
        complete(&rx);
        unsigned bytes = rx.used.items[(uint16_t)(rx.used.index - 1) % QUEUE].bytes;
        for (unsigned i = 0; i < bytes && i < sizeof(input); ++i) {
            if (input[i] == '\r' || input[i] == '\n') {
                if (!used) { continue; }
                line[used] = 0;
                used = 0;
                if (!instruction(line, disk)) { return 0; }
            } else if ((input[i] == 8 || input[i] == 127) && used) {
                --used;
            } else if (input[i] >= 32 && input[i] < 127 && used + 1 < sizeof(line)) {
                line[used++] = (char)input[i];
            }
        }
    }
}
