#include "watchdog.h"
#include "console.h"
#include "cpu.h"
#include "dt_resources.h"
#include "irq.h"
#include "mmu.h"
#include "resources.h"

enum {
    GWDT_WCS = 0x00u,
    GWDT_WOR = 0x08u,
    GWDT_WCV_LO = 0x10u,
    GWDT_WCV_HI = 0x14u,
    GWDT_WRR = 0x00u,
    GWDT_WCS_EN = 1u << 0,
    GWDT_WCS_WS0 = 1u << 1,
    GWDT_WCS_WS1 = 1u << 2,
    BCM_PM_RSTC = 0x1cu,
    BCM_PM_WDOG = 0x24u,
    BCM_PM_PASSWORD = 0x5a000000u,
    BCM_PM_RSTC_WRCFG_MASK = 0x30u,
    BCM_PM_RSTC_FULL_RESET = 0x20u,
    BCM_PM_RSTC_RESET = 0x102u,
    BCM_PM_WDOG_MAX = 0x000fffffu
};

static const char *wd_board;
static uintptr_t wd_dtb;
static struct watchdog_state wd_state;
static struct irq_peripheral_route wd_irq;
static unsigned wd_ticket;
static volatile bool wd_auto_pet;
static volatile uint64_t wd_deferred;

static void watchdog_deferred(void *ctx)
{
    (void)ctx;
    ++wd_deferred;
}

static bool same(const char *a, const char *b)
{
    if (!a || !b) { return false; }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static bool compat_has(const struct dt_node *node, const char *expected)
{
    const unsigned char *p;
    uint32_t n;
    if (dt_node_property(node, "compatible", &p, &n) != DT_FOUND || !n || p[n - 1]) { return false; }
    for (uint32_t i = 0; i < n;) {
        const char *s = (const char *)p + i;
        if (same(s, expected)) { return true; }
        while (i < n && p[i]) { ++i; }
        ++i;
    }
    return false;
}

static uint32_t mmio_read32(void *ctx, uint64_t base, unsigned offset)
{
    (void)ctx;
    uint32_t v = *(volatile uint32_t *)(uintptr_t)(base + offset);
#ifdef __aarch64__
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
    return v;
}

static void mmio_write32(void *ctx, uint64_t base, unsigned offset, uint32_t value)
{
    (void)ctx;
#ifdef __aarch64__
    __asm__ volatile("dsb sy" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(base + offset) = value;
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
    *(volatile uint32_t *)(uintptr_t)(base + offset) = value;
    __asm__ volatile("" ::: "memory");
#endif
}

static uint64_t hw_ticks(void *ctx)
{
    (void)ctx;
    return timer_ticks();
}

bool watchdog_discover(const char *board, const void *dtb, size_t bytes, struct watchdog_desc *out)
{
    if (!dtb || !bytes || !out) { return false; }
    *out = (struct watchdog_desc){0};
    if (same(board, "rpi5") || same(board, "rpi5-header")) {
        static const char path[] = "/soc@107c000000/watchdog@7d200000";
        struct dt_node node;
        struct dt_reg_range r;
        if (dt_device_state(dtb, bytes, path) != DT_ENABLED || dt_find_node(dtb, bytes, path, &node) != DT_FOUND ||
            !compat_has(&node, "brcm,bcm2712-pm") || dt_reg_range(dtb, bytes, path, &node, 0, &r) != DT_REG_CPU ||
            r.cpu != 0x107d200000ULL || r.bytes < 0x308u) {
            return false;
        }
        *out = (struct watchdog_desc){
            .kind = WATCHDOG_BCM2712_PM, .control_base = r.cpu, .control_span = r.bytes, .default_timeout_sec = 15u};
        return true;
    }
    if (!same(board, "qemu_virt")) { return false; }
    static const char path[] = "/watchdog@f001000";
    struct dt_node node;
    struct dt_reg_range r0, r1;
    if (dt_device_state(dtb, bytes, path) != DT_ENABLED || dt_find_node(dtb, bytes, path, &node) != DT_FOUND ||
        !compat_has(&node, "arm,sbsa-gwdt") || dt_reg_range(dtb, bytes, path, &node, 0, &r0) != DT_REG_CPU ||
        dt_reg_range(dtb, bytes, path, &node, 1, &r1) != DT_REG_CPU || r0.bytes < 0x1000u || r1.bytes < 0x1000u) {
        return false;
    }
    const unsigned char *p;
    uint32_t n;
    if (dt_node_property(&node, "interrupts", &p, &n) != DT_FOUND || n != 12 || dt_cell(p) != 0 ||
        dt_cell(p + 8) != 4) {
        return false;
    }
    uint32_t spi = dt_cell(p + 4);
    uint32_t tsec = 30u;
    if (dt_node_property(&node, "timeout-sec", &p, &n) == DT_FOUND && n == 4 && dt_cell(p)) { tsec = dt_cell(p); }
    *out = (struct watchdog_desc){
        .kind = WATCHDOG_SBSA_GWDT,
        .control_base = r0.cpu,
        .control_span = r0.bytes,
        .refresh_base = r1.cpu,
        .refresh_span = r1.bytes,
        .irq_intid = 32u + spi,
        .default_timeout_sec = tsec};
    return true;
}

bool watchdog_hw_arm(struct watchdog_state *s, uint32_t timeout_ms)
{
    if (!s || !s->io.read32 || !s->io.write32 || !s->io.ticks || !s->io.hz || !timeout_ms) { return false; }
    if (s->desc.kind == WATCHDOG_SBSA_GWDT) {
        uint64_t ticks = ((uint64_t)timeout_ms * s->io.hz) / 1000u;
        if (!ticks) { ticks = 1u; }
        if (ticks > UINT32_MAX) { ticks = UINT32_MAX; }
        s->io.write32(s->io.context, s->desc.control_base, GWDT_WCS, 0u);
        s->io.write32(s->io.context, s->desc.control_base, GWDT_WOR, (uint32_t)ticks);
        s->io.write32(s->io.context, s->desc.control_base, GWDT_WCS, GWDT_WCS_EN);
        s->io.write32(s->io.context, s->desc.refresh_base, GWDT_WRR, 0u);
        s->last_wcs = s->io.read32(s->io.context, s->desc.control_base, GWDT_WCS);
        if (!(s->last_wcs & GWDT_WCS_EN)) { return false; }
        s->timeout_ms = timeout_ms;
        s->armed = true;
        s->barked = false;
        return true;
    }
    if (s->desc.kind == WATCHDOG_BCM2712_PM) {
        uint32_t clamp = timeout_ms > 15000u ? 15000u : timeout_ms;
        uint32_t wdog_ticks = (clamp * 65536u) / 1000u;
        if (!wdog_ticks) { wdog_ticks = 1u; }
        if (wdog_ticks > BCM_PM_WDOG_MAX) { wdog_ticks = BCM_PM_WDOG_MAX; }
        uint32_t rstc = s->io.read32(s->io.context, s->desc.control_base, BCM_PM_RSTC);
        s->last_rstc = rstc;
        rstc = (rstc & ~BCM_PM_RSTC_WRCFG_MASK) | BCM_PM_RSTC_FULL_RESET;
        s->io.write32(s->io.context, s->desc.control_base, BCM_PM_WDOG, BCM_PM_PASSWORD | wdog_ticks);
        s->io.write32(s->io.context, s->desc.control_base, BCM_PM_RSTC, BCM_PM_PASSWORD | rstc);
        s->timeout_ms = clamp;
        s->armed = true;
        s->barked = false;
        return (s->io.read32(s->io.context, s->desc.control_base, BCM_PM_RSTC) & BCM_PM_RSTC_WRCFG_MASK) ==
            BCM_PM_RSTC_FULL_RESET;
    }
    return false;
}

bool watchdog_hw_feed(struct watchdog_state *s)
{
    if (!s || !s->armed || !s->io.write32 || !s->io.read32) { return false; }
    if (s->desc.kind == WATCHDOG_SBSA_GWDT) {
        s->io.write32(s->io.context, s->desc.refresh_base, GWDT_WRR, 0u);
        s->last_wcs = s->io.read32(s->io.context, s->desc.control_base, GWDT_WCS);
        ++s->feeds;
        return !(s->last_wcs & GWDT_WCS_WS0);
    }
    if (s->desc.kind == WATCHDOG_BCM2712_PM) {
        uint32_t wdog_ticks = (s->timeout_ms * 65536u) / 1000u;
        if (!wdog_ticks) { wdog_ticks = 1u; }
        if (wdog_ticks > BCM_PM_WDOG_MAX) { wdog_ticks = BCM_PM_WDOG_MAX; }
        s->io.write32(s->io.context, s->desc.control_base, BCM_PM_WDOG, BCM_PM_PASSWORD | wdog_ticks);
        ++s->feeds;
        return true;
    }
    return false;
}

bool watchdog_hw_disarm(struct watchdog_state *s)
{
    if (!s || !s->io.write32 || !s->io.read32) { return false; }
    s->armed = false;
    if (s->desc.kind == WATCHDOG_SBSA_GWDT) {
        s->io.write32(s->io.context, s->desc.refresh_base, GWDT_WRR, 0u);
        s->io.write32(s->io.context, s->desc.control_base, GWDT_WCS, 0u);
        s->last_wcs = s->io.read32(s->io.context, s->desc.control_base, GWDT_WCS);
        return (s->last_wcs & (GWDT_WCS_EN | GWDT_WCS_WS0 | GWDT_WCS_WS1)) == 0u;
    }
    if (s->desc.kind == WATCHDOG_BCM2712_PM) {
        s->io.write32(s->io.context, s->desc.control_base, BCM_PM_RSTC, BCM_PM_PASSWORD | BCM_PM_RSTC_RESET);
        s->last_rstc = s->io.read32(s->io.context, s->desc.control_base, BCM_PM_RSTC);
        return (s->last_rstc & BCM_PM_RSTC_WRCFG_MASK) == 0u;
    }
    return false;
}

bool watchdog_hw_ack(void *context)
{
    struct watchdog_state *s = context;
    if (!s || s->desc.kind != WATCHDOG_SBSA_GWDT) { return false; }
    uint32_t wcs = s->io.read32(s->io.context, s->desc.control_base, GWDT_WCS);
    s->last_wcs = wcs;
    if (!(wcs & GWDT_WCS_WS0)) { return false; }
    s->barked = true;
    ++s->barks;
    /* Refreshing clears WS0 and prevents Stage-2 reset; during test, disarm immediately. */
    if (wd_auto_pet) {
        s->io.write32(s->io.context, s->desc.refresh_base, GWDT_WRR, 0u);
        s->io.write32(s->io.context, s->desc.control_base, GWDT_WCS, 0u);
        s->armed = false;
    } else {
        s->io.write32(s->io.context, s->desc.refresh_base, GWDT_WRR, 0u);
        ++s->feeds;
    }
    return (s->io.read32(s->io.context, s->desc.control_base, GWDT_WCS) & GWDT_WCS_WS0) == 0u;
}

static bool ensure_init(void)
{
    if (wd_state.initialized) { return true; }
    if (!wd_board || !wd_dtb || !mmu_dma_compatible()) { return false; }
    struct watchdog_desc d;
    if (!watchdog_discover(wd_board, (const void *)wd_dtb, 0x200000, &d)) { return false; }
    wd_state = (struct watchdog_state){
        .desc = d, .io = {NULL, mmio_read32, mmio_write32, hw_ticks, timer_frequency()}, .initialized = true};
    return true;
}

static bool acquire_resources(const struct watchdog_desc *d)
{
    if (wd_ticket) { return true; }
    struct resource_range ranges[2] = {
        {RESOURCE_MMIO, 0, d->control_base, d->control_span}, {RESOURCE_MMIO, 0, d->refresh_base, d->refresh_span}};
    unsigned count = d->refresh_base ? 2u : 1u;
    wd_ticket = resource_acquire("watchdog", ranges, count);
    return wd_ticket != 0;
}

void watchdog_setup(const char *board, uintptr_t dtb)
{
    wd_board = board;
    wd_dtb = dtb;
    wd_state = (struct watchdog_state){0};
    wd_irq = (struct irq_peripheral_route){0};
    wd_ticket = 0;
    wd_auto_pet = false;
}

void watchdog_disarm_on_shutdown(void)
{
    if (!wd_state.initialized || !wd_state.armed) { return; }
    (void)watchdog_hw_disarm(&wd_state);
    if (wd_irq.ticket) { (void)irq_peripheral_close(&wd_irq, true); }
    if (wd_ticket) {
        (void)resource_release(wd_ticket);
        wd_ticket = 0;
    }
}

static bool same_prefix(const char *line, const char *prefix, uint32_t *arg)
{
    while (*prefix) {
        if (*line++ != *prefix++) { return false; }
    }
    if (*line != ' ') { return false; }
    while (*line == ' ') { ++line; }
    if (*line < '0' || *line > '9') { return false; }
    uint64_t v = 0;
    while (*line >= '0' && *line <= '9') {
        v = v * 10u + (uint64_t)(*line++ - '0');
        if (v > UINT32_MAX) { return false; }
    }
    *arg = (uint32_t)v;
    return !*line && *arg > 0u;
}

bool watchdog_command(const char *line)
{
    if (same(line, "watchdog status")) {
        if (!ensure_init()) {
            console_write("Watchdog hardware unavailable in device tree.\n");
            return true;
        }
        console_write("Watchdog kind=");
        console_write(wd_state.desc.kind == WATCHDOG_SBSA_GWDT ? "arm,sbsa-gwdt" : "brcm,bcm2712-pm");
        console_write(" armed=");
        console_u64(wd_state.armed);
        console_write(" timeout_ms=");
        console_u64(wd_state.timeout_ms);
        console_write(" feeds=");
        console_u64(wd_state.feeds);
        console_write(" barks=");
        console_u64(wd_state.barks);
        console_write(" irq_intid=");
        console_u64(wd_state.desc.irq_intid);
        console_write("\n");
        return true;
    }
    if (same(line, "watchdog off")) {
        if (!ensure_init()) {
            console_write("Watchdog hardware unavailable.\n");
            return true;
        }
        wd_auto_pet = false;
        bool disarmed = watchdog_hw_disarm(&wd_state);
        for (unsigned i = 0; i < 8u; ++i) { irq_run_deferred(); }
        bool irq_ok = !wd_irq.ticket || irq_peripheral_close(&wd_irq, disarmed);
        bool rel_ok = !wd_ticket || !disarmed || !irq_ok || (resource_release(wd_ticket) && (wd_ticket = 0, true));
        console_write(
            disarmed && irq_ok && rel_ok ? "Watchdog disarmed and claims released.\n"
                                         : "Watchdog disarm failed; claims retained.\n");
        return true;
    }
    if (same(line, "watchdog feed")) {
        console_write(
            wd_state.armed && watchdog_hw_feed(&wd_state) ? "Watchdog refreshed.\n"
                                                          : "Watchdog not armed or feed failed.\n");
        return true;
    }
    uint32_t ms = 0;
    if (same_prefix(line, "watchdog arm", &ms)) {
        if (!ensure_init() || !acquire_resources(&wd_state.desc)) {
            console_write("Watchdog unavailable or claim busy.\n");
            return true;
        }
        if (wd_state.desc.irq_intid && irq_timer_running() && !wd_irq.ticket) {
            (void)irq_peripheral_open(
                &wd_irq, "watchdog-bark", wd_state.desc.irq_intid, false, watchdog_hw_ack, watchdog_deferred,
                &wd_state);
        }
        bool ok = watchdog_hw_arm(&wd_state, ms);
        if (!ok) {
            (void)irq_peripheral_close(&wd_irq, true);
            if (wd_ticket && resource_release(wd_ticket)) { wd_ticket = 0; }
        }
        console_write(ok ? "Watchdog armed.\n" : "Watchdog arm failed.\n");
        return true;
    }
    if (same(line, "watchdog test")) {
        if (!ensure_init() || wd_state.desc.kind != WATCHDOG_SBSA_GWDT || !irq_timer_running()) {
            console_write("Watchdog bark test requires sbsa-gwdt and running GIC timer.\n");
            return true;
        }
        if (!acquire_resources(&wd_state.desc)) {
            console_write("Watchdog claim busy.\n");
            return true;
        }
        uint64_t before_barks = wd_state.barks, before_def = wd_deferred;
        wd_auto_pet = true;
        if (!wd_irq.ticket &&
            !irq_peripheral_open(
                &wd_irq, "watchdog-bark", wd_state.desc.irq_intid, false, watchdog_hw_ack, watchdog_deferred,
                &wd_state)) {
            if (resource_release(wd_ticket)) { wd_ticket = 0; }
            wd_auto_pet = false;
            console_write("Watchdog IRQ route unavailable.\n");
            return true;
        }
        bool armed = watchdog_hw_arm(&wd_state, 120u);
        if (armed) {
            uint64_t start = timer_ticks(), limit = timer_frequency() * 2;
            while (timer_ticks() - start < limit) {
                irq_run_deferred();
                if (wd_state.barks > before_barks && wd_deferred > before_def) { break; }
#ifdef __aarch64__
                __asm__ volatile("yield");
#endif
            }
        }
        wd_auto_pet = false;
        bool disarmed = watchdog_hw_disarm(&wd_state);
        for (unsigned i = 0; i < 8u; ++i) { irq_run_deferred(); }
        bool irq_closed = irq_peripheral_close(&wd_irq, disarmed);
        bool rel = disarmed && irq_closed && resource_release(wd_ticket);
        if (rel) { wd_ticket = 0; }
        console_write("Watchdog SBSA-GWDT intid=");
        console_u64(wd_state.desc.irq_intid);
        console_write(" barks=");
        console_u64(wd_state.barks - before_barks);
        console_write("\n");
        console_write(
            armed && wd_state.barks > before_barks && rel
                ? "PASS: sbsa-gwdt WS0 bark IRQ delivered, fed/disarmed, and claims restored.\n"
                : "FAIL: sbsa-gwdt watchdog test or restoration failed.\n");
        return true;
    }
    return false;
}
