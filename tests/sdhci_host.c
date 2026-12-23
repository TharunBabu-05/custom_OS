#include "sdhci.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { REG_CNT = 0x210 / 4 };
struct sd_mock {
    uint32_t regs[REG_CNT];
    uint8_t storage[64][512];
    uint8_t fifo[8][512];
    unsigned fifo_word, fifo_block, fifo_count;
    bool sdsc, present, writing, busy_prg;
    uint32_t rca, cur_lba, cmd;
    uint64_t ticks;
};

static uint32_t rd(void *ctx, unsigned off)
{
    struct sd_mock *m = ctx;
    if (off == 32u) {
        uint32_t v = 0;
        for (unsigned j = 0; j < 4; ++j) { v |= (uint32_t)m->fifo[m->fifo_block][m->fifo_word * 4u + j] << (j * 8u); }
        if (++m->fifo_word >= 128u) {
            m->fifo_word = 0;
            if (++m->fifo_block < m->fifo_count) {
                m->regs[48 / 4] |= (1u << 5);
            } else {
                m->regs[48 / 4] |= 2u;
            }
        }
        return v;
    }
    return m->regs[off / 4u];
}

static void wr(void *ctx, unsigned off, uint32_t val)
{
    struct sd_mock *m = ctx;
    if (off == 48u) {
        m->regs[48 / 4] &= ~val;
        return;
    }
    if (off == 32u) {
        for (unsigned j = 0; j < 4; ++j) { m->fifo[m->fifo_block][m->fifo_word * 4u + j] = (uint8_t)(val >> (j * 8u)); }
        if (++m->fifo_word >= 128u) {
            memcpy(m->storage[m->cur_lba + m->fifo_block], m->fifo[m->fifo_block], 512u);
            m->fifo_word = 0;
            if (++m->fifo_block < m->fifo_count) {
                m->regs[48 / 4] |= (1u << 4);
            } else {
                m->regs[48 / 4] |= 2u;
                m->busy_prg = true;
            }
        }
        return;
    }
    if (off == 12u) {
        m->cmd = (val >> 24) & 63u;
        m->regs[48 / 4] |= 1u;
        uint32_t arg = m->regs[8 / 4];
        if (m->cmd == 8u) {
            m->regs[16 / 4] = 0x1aa;
        } else if (m->cmd == 55u) {
            m->regs[16 / 4] = 32u;
        } else if (m->cmd == 41u) {
            m->regs[16 / 4] = (1u << 31) | (1u << 21) | (1u << 20) | (m->sdsc ? 0u : (1u << 30));
        } else if (m->cmd == 3u) {
            m->regs[16 / 4] = m->rca = 0xaaaa0000u;
        } else if (m->cmd == 9u) {
            if (m->sdsc) {
                /* CSD v1.0: C_SIZE=15, READ_BL_LEN=9 (512B), C_SIZE_MULT=0 => 16*4=64 sectors */
                m->regs[(16 + 12) / 4] = 0u;
                m->regs[(16 + 8) / 4] = (9u << 8);
                m->regs[(16 + 4) / 4] = (15u << 22);
            } else {
                m->regs[(16 + 12) / 4] = (1u << 22);
                m->regs[(16 + 4) / 4] = (0u << 8);
            }
        } else if (m->cmd == 7u) {
            m->regs[16 / 4] = 0x700u;
            m->regs[48 / 4] |= 2u;
        } else if (m->cmd == 16u) {
            m->regs[16 / 4] = 0x900u;
        } else if (m->cmd == 13u) {
            if (m->busy_prg) {
                m->busy_prg = false;
                m->regs[16 / 4] = (7u << 9);
            } else {
                m->regs[16 / 4] = (4u << 9) | (1u << 8);
            }
        } else if (m->cmd == 17u || m->cmd == 18u || m->cmd == 24u || m->cmd == 25u) {
            uint32_t lba = m->sdsc ? arg / 512u : arg;
            uint32_t cnt = (m->regs[4 / 4] >> 16) & 0xffffu;
            if (!cnt) { cnt = 1u; }
            m->cur_lba = lba;
            m->fifo_block = 0;
            m->fifo_word = 0;
            m->fifo_count = cnt;
            m->regs[16 / 4] = 0x900u;
            if (m->cmd == 17u || m->cmd == 18u) {
                for (unsigned b = 0; b < cnt; ++b) { memcpy(m->fifo[b], m->storage[lba + b], 512u); }
                m->regs[48 / 4] |= (1u << 5);
            } else {
                m->regs[48 / 4] |= (1u << 4);
            }
        }
        return;
    }
    if (off == 44u) {
        if (val & (7u << 24)) { val &= ~(7u << 24); }
        if (val & 1u) { val |= 2u; }
        m->regs[off / 4u] = val;
        return;
    }
    m->regs[off / 4u] = val;
}

static void wr8(void *ctx, unsigned off, uint8_t val)
{
    struct sd_mock *m = ctx;
    uint32_t r = m->regs[off / 4u];
    unsigned shift = (off & 3u) * 8u;
    r = (r & ~(0xffu << shift)) | ((uint32_t)val << shift);
    if (off == 41u) { r = (r & ~(1u << 8)) | ((val & 1u) ? (1u << 8) : 0u); }
    m->regs[off / 4u] = r;
}
static bool card_p(void *ctx) { return ((struct sd_mock *)ctx)->present; }
static uint64_t ticks(void *ctx) { return ++((struct sd_mock *)ctx)->ticks; }

int main(void)
{
    for (int sdsc = 0; sdsc < 2; ++sdsc) {
        struct sd_mock m = {.sdsc = sdsc != 0, .present = true};
        m.regs[36 / 4] = 3u << 16;
        m.regs[64 / 4] = (1u << 24) | (100u << 8);
        m.regs[0xfc / 4] = 2u << 16;
        struct sdhci_host h = {0};
        struct block_device dev = {0};
        const struct sdhci_io io = {rd, wr, ticks, &m, 1000000ULL};

        assert(sdhci_open(&h, &io, wr8, card_p, false, &dev));
        assert(((m.regs[44 / 4] >> 8) & 255u) == 125u);
        assert(dev.write == NULL && dev.flush == NULL && dev.capacity_known);
        assert(sdhci_write_sector(&h, 0, m.storage[0]) == BLOCK_UNSUPPORTED);
        assert(sdhci_close(&h, wr8));

        assert(sdhci_open(&h, &io, wr8, card_p, true, &dev));
        assert(dev.write && dev.flush && dev.read_batch && dev.write_batch);
        assert(sdsc ? dev.sectors == 64u : dev.sectors == 1024u);

        uint8_t tx[2 * 512], rx[2 * 512];
        for (unsigned i = 0; i < sizeof(tx); ++i) { tx[i] = (uint8_t)(i * 37u + sdsc); }
        assert(dev.write_batch(dev.context, 10u, tx, 2u) == BLOCK_OK);
        assert(dev.flush(dev.context) == BLOCK_OK);
        assert(dev.read_batch(dev.context, 10u, rx, 2u) == BLOCK_OK);
        assert(memcmp(tx, rx, sizeof(tx)) == 0);

        /* Simulate removal fault, verify check_media and recover. */
        m.present = false;
        assert(dev.check_media(dev.context) == BLOCK_NOT_READY && !h.ready);
        assert(dev.read(dev.context, 0, rx) == BLOCK_NOT_READY);
        assert(sdhci_recover(&h) == BLOCK_NOT_READY);
        m.present = true;
        assert(sdhci_recover(&h) == BLOCK_OK && h.ready);
        assert(dev.read_batch(dev.context, 10u, rx, 2u) == BLOCK_OK && memcmp(tx, rx, sizeof(tx)) == 0);
        assert(sdhci_close(&h, wr8));
    }
    puts("PASS: SDHCI SDSC/SDHC open, write/batch, CMD13 flush, removal recovery, and close tests.");
    return 0;
}
