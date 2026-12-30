#include "watchdog.h"
#include "nvme.h"
#include "dt_resources.h"
#include "console.h"
#include "cpu.h"
#include "irq.h"
#include "mmu.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

void console_putc(char c) { (void)c; }
void console_write(const char *s) { (void)s; }
void console_hex(uint64_t v) { (void)v; }
void console_u64(uint64_t v) { (void)v; }
bool mmu_dma_compatible(void) { return true; }
bool irq_timer_running(void) { return false; }
void irq_run_deferred(void) {}
uint64_t timer_ticks(void) { return 0; }
uint64_t timer_frequency(void) { return 62500000ULL; }
bool irq_peripheral_open(
    struct irq_peripheral_route *r, const char *o, unsigned i, bool e, bool (*a)(void *), void (*d)(void *), void *c)
{
    (void)r;
    (void)o;
    (void)i;
    (void)e;
    (void)a;
    (void)d;
    (void)c;
    return false;
}
bool irq_peripheral_close(struct irq_peripheral_route *r, bool q)
{
    (void)r;
    (void)q;
    return true;
}

struct wd_mock {
    uint32_t wcs, wor, wcv_lo, wcv_hi, wrr_hits, pm_rstc, pm_wdog;
    uint64_t ticks;
};
static uint32_t wd_rd(void *ctx, uint64_t base, unsigned off)
{
    struct wd_mock *m = ctx;
    if (base == 0x0f001000ULL) { return off == 0x00u ? m->wcs : off == 0x08u ? m->wor : m->wcv_lo; }
    if (base == 0x107d200000ULL) { return off == 0x1cu ? m->pm_rstc : m->pm_wdog; }
    return 0u;
}
static void wd_wr(void *ctx, uint64_t base, unsigned off, uint32_t val)
{
    struct wd_mock *m = ctx;
    if (base == 0x0f001000ULL) {
        if (off == 0x00u) {
            m->wcs = (m->wcs & 6u) | (val & 1u);
        } else if (off == 0x08u) {
            m->wor = val;
        }
    } else if (base == 0x0f000000ULL && off == 0x00u) {
        ++m->wrr_hits;
        m->wcs &= ~6u;
        m->wcv_lo = m->wor;
    } else if (base == 0x107d200000ULL && (val & 0xff000000u) == 0x5a000000u) {
        if (off == 0x1cu) {
            m->pm_rstc = val & 0xffffffu;
        } else if (off == 0x24u) {
            m->pm_wdog = val & 0x000fffffu;
        }
    }
}
static uint64_t wd_ticks(void *ctx) { return ++((struct wd_mock *)ctx)->ticks; }

/* Simulated NVMe controller supporting 512B and 4K LBA geometry. */
struct nv_mock {
    uint32_t cap, cap_hi, cc, csts, aqa, asq_lo, acq_lo, asq_hi, acq_hi, io_sq_tail, io_cq_head;
    uint32_t *asq, *acq, *iosq, *iocq;
    uint8_t *io_buf;
    uint8_t disk[16][4096];
    unsigned lba_shift, cid_check, step;
    uint64_t ticks;
    bool fail_cmd, drop_completion;
};

static uint32_t nv_rd(void *ctx, unsigned off)
{
    struct nv_mock *n = ctx;
    if (off == 0x00u) { return n->cap; }
    if (off == 0x04u) { return n->cap_hi; }
    if (off == 0x14u) { return n->cc; }
    if (off == 0x1cu) { return n->csts; }
    return 0u;
}
static void
post_cqe(volatile uint32_t *cq, unsigned head, uint16_t sq_head, uint16_t sq_id, uint16_t cid, uint16_t status)
{
    static uint16_t phase = 1;
    (void)phase;
    uint32_t prev = cq[4u * head + 3u];
    uint16_t p = (uint16_t)(((prev >> 16) & 1u) ^ 1u);
    cq[4u * head + 0u] = 0u;
    cq[4u * head + 1u] = 0u;
    cq[4u * head + 2u] = ((uint32_t)sq_id << 16) | sq_head;
    cq[4u * head + 3u] = ((uint32_t)status << 17) | ((uint32_t)p << 16) | cid;
}
static void nv_wr(void *ctx, unsigned off, uint32_t v)
{
    struct nv_mock *n = ctx;
    if (off == 0x14u) {
        n->cc = v;
        n->csts = (v & 1u) ? 1u : 0u;
        return;
    }
    if (off == 0x24u) {
        n->aqa = v;
        return;
    }
    if (off == 0x28u) {
        n->asq_lo = v;
        return;
    }
    if (off == 0x2cu) {
        n->asq_hi = v;
        uint64_t addr = (((uint64_t)v << 32) | n->asq_lo) - 0x1000000000ULL;
        n->asq = (uint32_t *)(uintptr_t)addr;
        return;
    }
    if (off == 0x30u) {
        n->acq_lo = v;
        return;
    }
    if (off == 0x34u) {
        n->acq_hi = v;
        uint64_t addr = (((uint64_t)v << 32) | n->acq_lo) - 0x1000000000ULL;
        n->acq = (uint32_t *)(uintptr_t)addr;
        return;
    }
    if (off == 0x1000u) {
        unsigned idx = (v + NVME_QUEUE_DEPTH - 1u) % NVME_QUEUE_DEPTH;
        uint32_t *sq = n->asq + 16u * idx;
        uint32_t op = sq[0] & 0xffu, cid = sq[0] >> 16, ns = sq[1];
        uint64_t prp = ((uint64_t)sq[7] << 32) | sq[6];
        uint8_t *buf = prp ? (uint8_t *)(uintptr_t)(prp - 0x1000000000ULL) : NULL;
        if (op == 6u) {
            memset(buf, 0, 4096u);
            if (sq[10] == 1u) {
                buf[0] = 'O';
                buf[1] = 'U';
                buf[520] = 4;
            } else if (sq[10] == 2u) {
                const uint32_t ids[] = {1, 7};
                memcpy(buf, ids, sizeof(ids));
            } else {
                uint64_t ncap = 16u;
                memcpy(buf, &ncap, 8u);
                buf[25] = 1u;
                buf[26] = 0u;
                buf[128 + 2] = (uint8_t)n->lba_shift;
                buf[104] = (uint8_t)ns;
            }
        } else if (op == 5u) {
            n->iocq = (uint32_t *)(uintptr_t)(prp - 0x1000000000ULL);
        } else if (op == 1u) {
            n->iosq = (uint32_t *)(uintptr_t)(prp - 0x1000000000ULL);
        }
        (void)ns;
        post_cqe(n->acq, idx, (uint16_t)v, 0u, (uint16_t)cid, 0u);
        return;
    }
    if (off == 0x1000u + 2u * n->step) {
        if (n->drop_completion) { return; }
        unsigned idx = (v + NVME_QUEUE_DEPTH - 1u) % NVME_QUEUE_DEPTH;
        uint32_t *sq = n->iosq + 16u * idx;
        uint32_t op = sq[0] & 0xffu, cid = sq[0] >> 16;
        uint64_t prp = ((uint64_t)sq[7] << 32) | sq[6];
        uint8_t *buf = prp ? (uint8_t *)(uintptr_t)(prp - 0x1000000000ULL) : NULL;
        uint32_t lba = sq[10];
        size_t blk = 1u << n->lba_shift;
        if (op == 2u || op == 1u) {
            for (uint32_t i = 0; i <= sq[12]; ++i) {
                assert(lba + i < 16 && (i + 1) * blk <= 4096);
                if (op == 2u) {
                    memcpy(buf + i * blk, n->disk[lba + i], blk);
                } else {
                    memcpy(n->disk[lba + i], buf + i * blk, blk);
                }
            }
        } else if (op == 9u) {
            uint32_t fields[4];
            memcpy(fields, buf, sizeof(fields));
            assert(sq[10] == 0 && sq[11] == 4 && !fields[0] && !fields[3]);
            assert(fields[1] && fields[2] < 16 && fields[1] <= 16 - fields[2]);
            for (uint32_t i = 0; i < fields[1]; ++i) { memset(n->disk[fields[2] + i], 0, blk); }
        }
        post_cqe(n->iocq, idx, (uint16_t)v, 1u, (uint16_t)cid, n->fail_cmd ? 1u : 0u);
    }
}
static uint64_t nv_ticks(void *c) { return ++((struct nv_mock *)c)->ticks; }

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    static unsigned char dtb[128 * 1024];
    size_t n = fread(dtb, 1, sizeof(dtb), f);
    assert(n > 40 && feof(f));
    fclose(f);

    struct watchdog_desc desc;
    assert(watchdog_discover("rpi5", dtb, n, &desc));
    assert(desc.kind == WATCHDOG_BCM2712_PM && desc.control_base == 0x107d200000ULL);

    struct wd_mock wm = {.pm_rstc = 0x100u};
    struct watchdog_state bcm = {.desc = desc, .io = {&wm, wd_rd, wd_wr, wd_ticks, 62500000ULL}, .initialized = true};
    assert(watchdog_hw_arm(&bcm, 1000u));
    assert((wm.pm_rstc & 0x30u) == 0x20u && wm.pm_wdog == 65536u);
    assert(watchdog_hw_feed(&bcm) && bcm.feeds == 1u);
    assert(watchdog_hw_disarm(&bcm) && (wm.pm_rstc & 0x30u) == 0u);

    struct wd_mock gm = {0};
    struct watchdog_state gwdt = {
        .desc =
            {.kind = WATCHDOG_SBSA_GWDT,
             .control_base = 0x0f001000ULL,
             .refresh_base = 0x0f000000ULL,
             .control_span = 0x1000u,
             .refresh_span = 0x1000u,
             .irq_intid = 42u},
        .io = {&gm, wd_rd, wd_wr, wd_ticks, 62500000ULL},
        .initialized = true};
    assert(watchdog_hw_arm(&gwdt, 100u));
    assert((gm.wcs & 1u) && gm.wor == 6250000u && gm.wrr_hits == 1u);
    assert(watchdog_hw_feed(&gwdt) && gm.wrr_hits == 2u);
    gm.wcs |= 2u;
    assert(watchdog_hw_ack(&gwdt) && gwdt.barks == 1u && !(gm.wcs & 2u));
    assert(watchdog_hw_disarm(&gwdt) && !(gm.wcs & 1u));

    _Alignas(4096) static uint8_t dma_mem[NVME_DMA_PAGES * 4096u];
    for (int shift = 9; shift <= 12; shift += 3) {
        struct nv_mock nm = {.cap = 0x0f00003fu, .cap_hi = 32u, .lba_shift = (unsigned)shift, .step = 4u};
        uint64_t dma_base = (uint64_t)(uintptr_t)dma_mem + 0x1000000000ULL;
        const struct nvme_io_ops ops = {
            .context = &nm,
            .read32 = nv_rd,
            .write32 = nv_wr,
            .ticks = nv_ticks,
            .hz = 1000000ULL,
            .dma_base = dma_base,
            .phys_base = dma_mem};
        struct nvme_controller ctrl;
        assert(nvme_core_init(&ctrl, &ops));
        struct block_device bdev;
        nvme_core_block_device(&ctrl, "nvme-test", true, &bdev);
        assert(bdev.sectors == (shift == 12 ? 128u : 16u));

        uint8_t tx[512], rx[512], neighbor[512];
        memset(neighbor, 0x33u, sizeof(neighbor));
        memcpy(nm.disk[1], neighbor, 512u);
        for (unsigned i = 0; i < 512u; ++i) { tx[i] = (uint8_t)(i ^ shift); }
        uint64_t sec = shift == 12 ? 9u : 1u;
        assert(bdev.write(bdev.context, sec, tx) == BLOCK_OK);
        assert(bdev.flush(bdev.context) == BLOCK_OK);
        assert(bdev.read(bdev.context, sec, rx) == BLOCK_OK && memcmp(tx, rx, 512u) == 0);
        if (shift == 12) { assert(bdev.read(bdev.context, 8u, rx) == BLOCK_OK && memcmp(neighbor, rx, 512u) == 0); }
        uint8_t run[4096], check[4096];
        memset(run, 0x7d, sizeof(run));
        assert(bdev.batch_sectors == 8 && bdev.discard && bdev.write_batch && bdev.read_batch);
        unsigned commands = ctrl.commands;
        assert(bdev.write_batch(bdev.context, 8, run, 8) == BLOCK_OK);
        assert(bdev.read_batch(bdev.context, 8, check, 8) == BLOCK_OK);
        assert(ctrl.commands == commands + 2 && !memcmp(run, check, sizeof(run)));
        if (shift == 12) { assert(bdev.discard(bdev.context, 9, 1) == BLOCK_UNSUPPORTED); }
        assert(bdev.discard(bdev.context, 8, 8) == BLOCK_OK);
        assert(bdev.read_batch(bdev.context, 8, check, 8) == BLOCK_OK);
        for (unsigned i = 0; i < sizeof(check); ++i) { assert(!check[i]); }
        if (shift == 12) { assert(bdev.write(bdev.context, sec, tx) == BLOCK_OK); }
        assert(bdev.read(bdev.context, bdev.sectors, rx) == BLOCK_RANGE);
        nm.fail_cmd = true;
        assert(bdev.read(bdev.context, 0u, rx) == BLOCK_IO);
        nm.fail_cmd = false;
        nm.drop_completion = true;
        ctrl.timeout_ms = 1;
        assert(bdev.read(bdev.context, sec, rx) == BLOCK_TIMEOUT && !ctrl.ready);
        assert(bdev.read(bdev.context, sec, rx) == BLOCK_NOT_READY);
        nm.drop_completion = false;
        assert(nvme_core_recover(&ctrl));
        assert(bdev.read(bdev.context, sec, rx) == BLOCK_OK && memcmp(tx, rx, 512u) == 0);
        nm.lba_shift = shift == 12 ? 9u : 12u;
        assert(!nvme_core_recover(&ctrl));
        assert(bdev.read(bdev.context, sec, rx) == BLOCK_NOT_READY);
        assert(nvme_core_shutdown(&ctrl));
        assert(!nvme_core_init_namespace(&ctrl, &ops, 9));
        assert(nvme_core_init_namespace(&ctrl, &ops, 7) && ctrl.nguid[0] == 7 && ctrl.namespace_id == 7);
        assert(nvme_core_recover(&ctrl) && ctrl.namespace_id == 7);
        assert(nvme_core_shutdown(&ctrl));
    }
    puts("PASS: SBSA-GWDT/BCM2712-PM watchdog and shared NVMe 512B/4K DMA/flush/shutdown tests.");
    return 0;
}
