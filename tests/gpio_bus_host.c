#include "gpio.h"
#include "rp1_bus.h"
#include "resources.h"
#include "dt_resources.h"
#include "user_abi.h"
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
uint64_t timer_frequency(void) { return 1000000ULL; }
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

static uint8_t pl_regs[0x420];
static uint32_t pl_rd(void *ctx, unsigned off)
{
    (void)ctx;
    if (off <= 0x3fcu) {
        uint8_t mask = (uint8_t)(off >> 2);
        return pl_regs[0x3fc] & mask;
    }
    if (off == 0x414u) { return pl_regs[0x414]; }
    if (off == 0x418u) { return pl_regs[0x414] & pl_regs[0x410]; }
    return pl_regs[off];
}
static void pl_wr(void *ctx, unsigned off, uint32_t val)
{
    (void)ctx;
    if (off <= 0x3fcu) {
        uint8_t mask = (uint8_t)(off >> 2);
        uint8_t prev = pl_regs[0x3fc];
        uint8_t next = (uint8_t)((prev & ~mask) | (val & mask));
        pl_regs[0x3fc] = next;
        for (unsigned p = 0; p < 8; ++p) {
            uint8_t b = (uint8_t)(1u << p);
            if (!(pl_regs[0x400] & b)) { continue; }
            bool edge_mode = !(pl_regs[0x404] & b);
            if (edge_mode) {
                bool rise = !(prev & b) && (next & b);
                bool fall = (prev & b) && !(next & b);
                bool trig = (pl_regs[0x408] & b) ? (rise || fall) : (pl_regs[0x40c] & b) ? rise : fall;
                if (trig) { pl_regs[0x414] |= b; }
            }
        }
        return;
    }
    if (off == 0x41cu) {
        pl_regs[0x414] &= (uint8_t)~val;
        return;
    }
    pl_regs[off] = (uint8_t)val;
    if (off == 0x404u || off == 0x40cu || off == 0x410u) {
        for (unsigned p = 0; p < 8; ++p) {
            uint8_t b = (uint8_t)(1u << p);
            if ((pl_regs[0x404] & b) && (((pl_regs[0x3fc] & b) != 0) == ((pl_regs[0x40c] & b) != 0))) {
                pl_regs[0x414] |= b;
            }
        }
    }
}

static void test_pl061(void)
{
    memset(pl_regs, 0, sizeof(pl_regs));
    pl_regs[0x400] = 0x08;
    pl_regs[0x3fc] = 0x08;
    pl_regs[0x40c] = 0x08;
    pl_regs[0x410] = 0x08;
    struct pl061_device dev;
    const struct gpio_mmio io = {NULL, pl_rd, pl_wr};
    assert(pl061_init(&dev, &io, 0x09030000ULL, 39u));
    assert(pl061_config_pin(&dev, 2u, true, false));
    bool val = true;
    assert(pl061_read_pin(&dev, 2u, &val) && !val);
    assert(pl061_config_irq(&dev, 2u, GPIO_IRQ_RISING, true));
    assert(pl061_config_pin(&dev, 2u, true, true));
    assert(pl_regs[0x414] & (1u << 2));
    assert(pl061_irq_ack(&dev));
    assert(dev.pin_events[2] == 1 && dev.total_irqs == 1);
    assert(!(pl_regs[0x414] & (1u << 2)));
    assert(pl061_config_irq(&dev, 2u, GPIO_IRQ_LEVEL_HIGH, true));
    pl_wr(NULL, 0x410u, pl_regs[0x410]);
    assert(pl_regs[0x414] & (1u << 2));
    assert(pl061_irq_ack(&dev));
    assert(dev.pin_events[2] == 2 && !(pl_regs[0x410] & (1u << 2)));
    assert(pl061_restore(&dev));
    assert(pl_regs[0x400] == 0x08 && (pl_regs[0x3fc] & 0x08) == 0x08 && pl_regs[0x410] == 0x08);
    assert(dev.saved_dir == 0x08);
}

struct mock_rp1 {
    uint32_t gpio_ctrl[28], gpio_stat[28], pad[28], rio_out, rio_oe, proc_inte, proc_ints, pcie_inte;
    uint32_t ic_con, ic_tar, ic_imr, ic_en, ic_raw, ic_tx_abrt, ic_status;
    uint8_t i2c_rx_fifo[16];
    unsigned i2c_rx_head, i2c_rx_tail, i2c_tx_count;
    bool i2c_abort_next;
    uint32_t spi_c0, spi_c1, spi_en, spi_ser, spi_baud, spi_imr, spi_sr;
    uint8_t spi_fifo[16];
    unsigned spi_head, spi_tail;
    bool spi_dfs32, fail_restore;
    uint32_t pwm_gctrl, pwm_cctrl[4], pwm_range[4], pwm_phase[4], pwm_duty[4];
    uint64_t ticks;
};

static bool rp1_gpio_rd(void *c, uint32_t off, uint32_t *out)
{
    struct mock_rp1 *m = c;
    if (off < 28u * 8u) {
        *out = (off & 4u) ? m->gpio_ctrl[off / 8u] : m->gpio_stat[off / 8u];
        return true;
    }
    if (off == 0x104u) {
        *out = m->proc_inte;
        return true;
    }
    if (off == 0x10cu) {
        *out = m->proc_ints;
        return true;
    }
    if (off == 0x11cu) {
        *out = m->pcie_inte;
        return true;
    }
    if (off == 0x10000u) {
        *out = m->rio_out;
        return true;
    }
    if (off == 0x10004u) {
        *out = m->rio_oe;
        return true;
    }
    if (off >= 0x20004u && off < 0x20004u + 28u * 4u) {
        *out = m->pad[(off - 0x20004u) / 4u];
        return true;
    }
    return false;
}
static bool rp1_gpio_wr(void *c, uint32_t off, uint32_t v)
{
    struct mock_rp1 *m = c;
    if (off < 28u * 8u && (off & 4u)) {
        unsigned p = off / 8u;
        m->gpio_ctrl[p] = v & ~(1u << 28);
        if (v & (1u << 28)) {
            m->proc_ints &= ~(1u << p);
            m->gpio_stat[p] &= ~(1u << 25);
        }
        return true;
    }
    if (off == 0x104u) {
        m->proc_inte = v;
        return true;
    }
    if (off == 0x11cu) {
        m->pcie_inte = v;
        return true;
    }
    if (off == 0x12000u) {
        uint32_t rising = (~m->rio_out) & v;
        m->rio_out |= v;
        m->proc_ints |= (rising & m->proc_inte);
        for (unsigned p = 0; p < 28; ++p) {
            if (rising & (1u << p)) { m->gpio_stat[p] |= 1u << 25; }
        }
        return true;
    }
    if (off == 0x13000u) {
        m->rio_out &= ~v;
        return true;
    }
    if (off == 0x12004u) {
        m->rio_oe |= v;
        return true;
    }
    if (off == 0x13004u) {
        m->rio_oe &= ~v;
        return true;
    }
    if (off >= 0x20004u && off < 0x20004u + 28u * 4u) {
        m->pad[(off - 0x20004u) / 4u] = m->fail_restore ? v ^ 1u : v;
        return true;
    }
    return false;
}

static bool i2c_rd(void *c, uint32_t off, uint32_t *out)
{
    struct mock_rp1 *m = c;
    ++m->ticks;
    switch (off) {
        case 0x00u: *out = m->ic_con; return true;
        case 0x04u: *out = m->ic_tar; return true;
        case 0x10u:
            *out = m->i2c_rx_head != m->i2c_rx_tail ? m->i2c_rx_fifo[(m->i2c_rx_tail++) % 16u] : 0u;
            return true;
        case 0x30u: *out = m->ic_imr; return true;
        case 0x34u: *out = m->ic_raw; return true;
        case 0x40u:
            m->ic_raw = 0;
            *out = 0;
            return true;
        case 0x54u:
            m->ic_raw &= ~(1u << 6);
            *out = 0;
            return true;
        case 0x6cu: *out = m->ic_en; return true;
        case 0x70u:
            *out = (m->ic_status & ~8u) | ((m->i2c_rx_head != m->i2c_rx_tail) ? 8u : 0u) | (4u | 2u);
            return true;
        case 0x80u: *out = m->ic_tx_abrt; return true;
        case 0x9cu: *out = m->ic_en & 1u; return true;
        default: return false;
    }
}
static bool i2c_wr(void *c, uint32_t off, uint32_t v)
{
    struct mock_rp1 *m = c;
    switch (off) {
        case 0x00u: m->ic_con = v; return true;
        case 0x04u: m->ic_tar = v; return true;
        case 0x10u:
            if (m->i2c_abort_next) {
                m->i2c_abort_next = false;
                m->ic_raw |= (1u << 6);
                m->ic_tx_abrt = 1u;
                return true;
            }
            if (v & (1u << 8)) {
                unsigned slot = m->i2c_rx_head++;
                m->i2c_rx_fifo[slot % 16u] = (uint8_t)(0x41u + slot);
            } else {
                ++m->i2c_tx_count;
            }
            return true;
        case 0x30u: m->ic_imr = v; return true;
        case 0x6cu: m->ic_en = v; return true;
        default: return false;
    }
}

static bool spi_rd(void *c, uint32_t off, uint32_t *out)
{
    struct mock_rp1 *m = c;
    ++m->ticks;
    switch (off) {
        case 0x00u: *out = m->spi_c0; return true;
        case 0x04u: *out = m->spi_c1; return true;
        case 0x08u: *out = m->spi_en; return true;
        case 0x10u: *out = m->spi_ser; return true;
        case 0x14u: *out = m->spi_baud; return true;
        case 0x28u: *out = 2u | 4u | ((m->spi_head != m->spi_tail) ? 8u : 0u); return true;
        case 0x2cu: *out = m->spi_imr; return true;
        case 0x48u: *out = 0; return true;
        case 0x60u: *out = m->spi_head != m->spi_tail ? m->spi_fifo[(m->spi_tail++) % 16u] : 0u; return true;
        default: return false;
    }
}
static bool spi_wr(void *c, uint32_t off, uint32_t v)
{
    struct mock_rp1 *m = c;
    switch (off) {
        case 0x00u: m->spi_c0 = m->spi_dfs32 ? (v & ~0x0fu) : v; return true;
        case 0x04u: m->spi_c1 = v; return true;
        case 0x08u: m->spi_en = v; return true;
        case 0x10u: m->spi_ser = v; return true;
        case 0x14u: m->spi_baud = v; return true;
        case 0x2cu: m->spi_imr = v; return true;
        case 0x60u: m->spi_fifo[(m->spi_head++) % 16u] = (uint8_t)(v & 0xffu); return true;
        default: return false;
    }
}

static bool pwm_rd(void *c, uint32_t off, uint32_t *out)
{
    struct mock_rp1 *m = c;
    if (off == 0u) {
        *out = m->pwm_gctrl & 0x7fffffffu;
        return true;
    }
    unsigned ch = (off - 0x14u) / 0x10u, fld = (off - 0x14u) % 0x10u;
    if (off < 0x14u || ch >= 4u) { return false; }
    *out = fld == 0u ? m->pwm_cctrl[ch] : fld == 4u ? m->pwm_range[ch] : fld == 8u ? m->pwm_phase[ch] : m->pwm_duty[ch];
    return true;
}
static bool pwm_wr(void *c, uint32_t off, uint32_t v)
{
    struct mock_rp1 *m = c;
    if (off == 0u) {
        m->pwm_gctrl = v & 15u;
        return true;
    }
    unsigned ch = (off - 0x14u) / 0x10u, fld = (off - 0x14u) % 0x10u;
    if (off < 0x14u || ch >= 4u) { return false; }
    if (fld == 0u) {
        m->pwm_cctrl[ch] = v;
    } else if (fld == 4u) {
        m->pwm_range[ch] = v;
    } else if (fld == 8u) {
        m->pwm_phase[ch] = v;
    } else {
        m->pwm_duty[ch] = v;
    }
    return true;
}
static uint64_t m_ticks(void *c) { return ++((struct mock_rp1 *)c)->ticks; }

static void test_rp1_buses_and_dt(const unsigned char *dtb, size_t n)
{
    struct rp1_bus_desc bd;
    assert(rp1_bus_discover(dtb, n, RP1_BUS_I2C, 0u, &bd) && bd.cpu_base == 0x1f00070000ULL && bd.irq_line == 7u);
    assert(rp1_bus_discover(dtb, n, RP1_BUS_SPI, 0u, &bd) && bd.cpu_base == 0x1f00050000ULL && bd.irq_line == 0x13u);
    uint64_t first;
    uint32_t last;
    assert(bd.offset == 0x50000u && !bd.enabled && !rp1_bus_live_range(&bd, &first, &last));
    bd.enabled = true;
    assert(
        rp1_bus_live_range(&bd, &first, &last) && first == RP1_LIVE_BASE + 0x50000 && last == 0x50000 + bd.bytes - 1);
    bd.bytes = RP1_LIVE_BYTES - bd.offset + 1;
    assert(!rp1_bus_live_range(&bd, &first, &last));
    bd.offset = RP1_LIVE_BYTES;
    bd.bytes = 4;
    assert(!rp1_bus_live_range(&bd, &first, &last));
    assert(rp1_bus_discover(dtb, n, RP1_BUS_PWM, 1u, &bd) && bd.cpu_base == 0x1f0009c000ULL);
    assert(!rp1_bus_discover(dtb, n, RP1_BUS_PWM, 2u, &bd));

    struct mock_rp1 m = {0};
    m.gpio_ctrl[17] = 31u;
    m.pad[17] = 0x90u;
    m.proc_inte = 0x04u;
    const struct xhci_observer gpio = {rp1_gpio_rd, &m, 0x20074u};
    struct rp1_gpio_sample s = {0};
    assert(rp1_gpio_irq_self_test(&gpio, rp1_gpio_wr, 17u, &s) == RP1_GPIO_OK && s.pad && s.rio);
    assert(m.gpio_ctrl[17] == 31u && m.pad[17] == 0x90u && m.proc_inte == 0x04u);
    m.rio_oe = 1u << 17;
    assert(rp1_gpio_irq_self_test(&gpio, rp1_gpio_wr, 17u, &s) == RP1_GPIO_BUSY);
    m.rio_oe = 0u;
    m.fail_restore = true;
    assert(rp1_gpio_irq_self_test(&gpio, rp1_gpio_wr, 17u, &s) == RP1_GPIO_RESTORE);
    m.fail_restore = false;

    const struct rp1_bus_io i2c_io = {&m, i2c_rd, i2c_wr, m_ticks, 1000000ULL};
    m.ic_con = 0x55u;
    m.ic_tar = 0x22u;
    m.ic_imr = 0x11u;
    uint8_t tx[2] = {0x0au, 0x0bu}, rx[2] = {0};
    uint32_t abrt = 0;
    assert(rp1_i2c_xfer(&i2c_io, 0x50u, tx, 2u, rx, 2u, &abrt) == RP1_BUS_OK);
    assert(m.i2c_tx_count == 2u && rx[0] == 0x41u && rx[1] == 0x42u && m.ic_con == 0x55u && m.ic_tar == 0x22u);
    m.i2c_abort_next = true;
    assert(rp1_i2c_xfer(&i2c_io, 0x50u, tx, 1u, NULL, 0u, &abrt) == RP1_BUS_ABORT && abrt == 1u && m.ic_con == 0x55u);
    m.ic_status = 1u;
    assert(rp1_i2c_xfer(&i2c_io, 0x50u, tx, 1u, NULL, 0u, NULL) == RP1_BUS_BUSY);
    m.ic_status = 0u;

    const struct rp1_bus_io spi_io = {&m, spi_rd, spi_wr, m_ticks, 1000000ULL};
    for (int dfs32 = 0; dfs32 < 2; ++dfs32) {
        m.spi_dfs32 = dfs32 != 0;
        m.spi_c0 = dfs32 ? 0x00070000u : 0x00000127u;
        m.spi_baud = 8u;
        m.spi_imr = 0x03u;
        uint8_t stx[3] = {0x11u, 0x22u, 0x33u}, srx[3] = {0};
        assert(rp1_spi_xfer(&spi_io, 0u, 4u, 0u, true, stx, srx, 3u) == RP1_BUS_OK);
        assert(memcmp(stx, srx, 3u) == 0);
        assert(m.spi_c0 == (dfs32 ? 0x00070000u : 0x00000127u) && m.spi_baud == 8u);
    }

    const struct rp1_bus_io pwm_io = {&m, pwm_rd, pwm_wr, m_ticks, 1000000ULL};
    m.pwm_cctrl[1] = 5u;
    m.pwm_range[1] = 999u;
    m.pwm_duty[1] = 333u;
    struct rp1_pwm_saved saved = {0};
    assert(rp1_pwm_configure(&pwm_io, 1u, 2000u, 500u, &saved) == RP1_BUS_OK);
    assert(m.pwm_range[1] == 2000u && m.pwm_duty[1] == 500u);
    assert(rp1_pwm_restore(&pwm_io, 1u, &saved) == RP1_BUS_OK);
    assert(m.pwm_cctrl[1] == 5u && m.pwm_range[1] == 999u && m.pwm_duty[1] == 333u);
    assert(rp1_pwm_configure(&pwm_io, 1u, 100u, 200u, &saved) == RP1_BUS_ARG);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    FILE *f = fopen(argv[1], "rb");
    assert(f);
    static unsigned char dtb[128 * 1024];
    size_t n = fread(dtb, 1, sizeof(dtb), f);
    assert(n > 40 && feof(f));
    fclose(f);

    test_pl061();
    test_rp1_buses_and_dt(dtb, n);
    puts("PASS: PL061 GPIO IRQ, RP1 GPIO IRQ/I2C/SPI/PWM buses, fault recovery, and restore tests.");
    return 0;
}
