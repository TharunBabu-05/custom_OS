#include "gpio.h"
#include "console.h"
#include "cpu.h"
#include "dt_resources.h"
#include "gic.h"
#include "irq.h"
#include "mmu.h"
#include "resources.h"
#include "rp1_probe.h"
#include "user_abi.h"

enum {
    PL061_DATA = 0x3fc,
    PL061_DIR = 0x400,
    PL061_IS = 0x404,
    PL061_IBE = 0x408,
    PL061_IEV = 0x40c,
    PL061_IE = 0x410,
    PL061_RIS = 0x414,
    PL061_MIS = 0x418,
    PL061_IC = 0x41c
};

static const char *gpio_board_name;
static uintptr_t gpio_dtb;
static struct pl061_device qemu_gpio;
static struct {
    bool active;
    unsigned pin;
    volatile unsigned seen;
} irq_probe_state;

static inline void io_dmb(void)
{
#ifdef __aarch64__
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static inline void io_dsb(void)
{
#ifdef __aarch64__
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static inline void cpu_yield_hint(void)
{
#ifdef __aarch64__
    __asm__ volatile("yield");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

static uint32_t mmio_read32(void *context, unsigned offset)
{
    uint32_t value = *(volatile uint32_t *)((uintptr_t)context + offset);
    io_dmb();
    return value;
}

static void mmio_write32(void *context, unsigned offset, uint32_t value)
{
    io_dsb();
    *(volatile uint32_t *)((uintptr_t)context + offset) = value;
    io_dsb();
}

static uint32_t rd(const struct pl061_device *d, unsigned offset) { return d->io.read32(d->io.context, offset); }

static void wr(const struct pl061_device *d, unsigned offset, uint32_t value)
{ d->io.write32(d->io.context, offset, value); }

bool pl061_discover(const void *dtb, size_t bytes, uint64_t *base, uint64_t *span, unsigned *intid)
{
    if (!dtb || !bytes || !base || !span || !intid) { return false; }
    static const char node_path[] = "/pl061@9030000";
    struct dt_node node, gic;
    if (dt_device_state(dtb, bytes, node_path) != DT_ENABLED ||
        dt_find_node(dtb, bytes, node_path, &node) != DT_FOUND) {
        return false;
    }
    const unsigned char *p;
    uint32_t n;
    if (dt_node_property(&node, "compatible", &p, &n) != DT_FOUND || !n || p[n - 1]) { return false; }
    bool match = false;
    for (uint32_t i = 0; i < n;) {
        const char *s = (const char *)p + i;
        static const char want[] = "arm,pl061";
        uint32_t k = 0;
        while (s[k] && s[k] == want[k]) { ++k; }
        if (!s[k] && !want[k]) {
            match = true;
            break;
        }
        while (i < n && p[i]) { ++i; }
        ++i;
    }
    struct dt_reg_range range;
    if (!match || dt_reg_range(dtb, bytes, node_path, &node, 0, &range) != DT_REG_CPU || !range.cpu ||
        range.bytes < PL061_REG_SPAN) {
        return false;
    }
    if (dt_node_property(&node, "interrupts", &p, &n) != DT_FOUND || n != 12 || dt_cell(p) != 0 ||
        dt_cell(p + 8) != 4) {
        return false;
    }
    uint32_t spi = dt_cell(p + 4);
    if (spi > 987) { return false; }
    const unsigned char *ip;
    uint32_t ipn;
    uint32_t parent = 0;
    if (dt_node_property(&node, "interrupt-parent", &ip, &ipn) == DT_FOUND) {
        if (ipn != 4) { return false; }
        parent = dt_cell(ip);
    } else if (dt_property(dtb, bytes, "/", "interrupt-parent", &ip, &ipn) && ipn == 4) {
        parent = dt_cell(ip);
    }
    if (!parent || dt_find_phandle(dtb, bytes, parent, &gic, NULL) != DT_FOUND) { return false; }
    *base = range.cpu;
    *span = range.bytes;
    *intid = 32u + spi;
    return true;
}

bool pl061_init(struct pl061_device *dev, const struct gpio_mmio *io, uint64_t base, unsigned intid)
{
    if (!dev || !io || !io->read32 || !io->write32 || !base) { return false; }
    *dev = (struct pl061_device){.io = *io, .base = base, .intid = intid, .initialized = true, .saved_valid = true};
    dev->saved_dir = (uint8_t)rd(dev, PL061_DIR);
    dev->saved_data = (uint8_t)rd(dev, PL061_DATA);
    dev->saved_is = (uint8_t)rd(dev, PL061_IS);
    dev->saved_ibe = (uint8_t)rd(dev, PL061_IBE);
    dev->saved_iev = (uint8_t)rd(dev, PL061_IEV);
    dev->saved_ie = (uint8_t)rd(dev, PL061_IE);
    return true;
}

bool pl061_config_pin(struct pl061_device *dev, unsigned pin, bool output, bool value)
{
    if (!dev || !dev->initialized || pin >= PL061_PINS) { return false; }
    uint32_t mask = 1u << pin;
    uint32_t dir = rd(dev, PL061_DIR) & 0xffu;
    if (output) {
        wr(dev, 4u << pin, value ? mask : 0u);
        dir |= mask;
        wr(dev, PL061_DIR, dir);
        wr(dev, 4u << pin, value ? mask : 0u);
    } else {
        dir &= ~mask;
        wr(dev, PL061_DIR, dir);
    }
    return ((rd(dev, PL061_DIR) & mask) != 0) == output;
}

bool pl061_read_pin(const struct pl061_device *dev, unsigned pin, bool *value)
{
    if (!dev || !dev->initialized || !value || pin >= PL061_PINS) { return false; }
    *value = (rd(dev, 4u << pin) & (1u << pin)) != 0;
    return true;
}

bool pl061_config_irq(struct pl061_device *dev, unsigned pin, enum gpio_irq_trigger trigger, bool enable)
{
    if (!dev || !dev->initialized || pin >= PL061_PINS) { return false; }
    uint32_t mask = 1u << pin;
    uint32_t ie = rd(dev, PL061_IE) & ~mask;
    wr(dev, PL061_IE, ie);
    uint32_t is = rd(dev, PL061_IS) & ~mask;
    uint32_t ibe = rd(dev, PL061_IBE) & ~mask;
    uint32_t iev = rd(dev, PL061_IEV) & ~mask;
    switch (trigger) {
        case GPIO_IRQ_NONE: enable = false; break;
        case GPIO_IRQ_RISING: iev |= mask; break;
        case GPIO_IRQ_FALLING: break;
        case GPIO_IRQ_BOTH: ibe |= mask; break;
        case GPIO_IRQ_LEVEL_HIGH:
            is |= mask;
            iev |= mask;
            break;
        case GPIO_IRQ_LEVEL_LOW: is |= mask; break;
        default: return false;
    }
    wr(dev, PL061_IS, is);
    wr(dev, PL061_IBE, ibe);
    wr(dev, PL061_IEV, iev);
    wr(dev, PL061_IC, mask);
    if (enable) {
        dev->armed_mask |= mask;
        wr(dev, PL061_IE, ie | mask);
    } else {
        dev->armed_mask &= ~mask;
    }
    return true;
}

bool pl061_irq_ack(void *context)
{
    struct pl061_device *dev = context;
    if (!dev || !dev->initialized) { return false; }
    uint32_t mis = rd(dev, PL061_MIS) & dev->armed_mask;
    uint32_t ris = rd(dev, PL061_RIS) & dev->armed_mask;
    uint32_t fired = mis ? mis : ris;
    if (!fired) { return false; }
    dev->last_mis = fired;
    uint32_t is = rd(dev, PL061_IS);
    /* Mask any level-triggered source until deferred service clears it. */
    if (fired & is) { wr(dev, PL061_IE, rd(dev, PL061_IE) & ~(fired & is)); }
    wr(dev, PL061_IC, fired);
    for (unsigned i = 0; i < PL061_PINS; ++i) {
        if (fired & (1u << i)) { ++dev->pin_events[i]; }
    }
    ++dev->total_irqs;
    return (rd(dev, PL061_MIS) & dev->armed_mask) == 0;
}

bool pl061_restore(struct pl061_device *dev)
{
    if (!dev || !dev->initialized || !dev->saved_valid) { return false; }
    wr(dev, PL061_IE, 0);
    wr(dev, PL061_IC, 0xffu);
    dev->armed_mask = 0;
    wr(dev, PL061_DIR, dev->saved_dir);
    wr(dev, PL061_DATA, dev->saved_data);
    wr(dev, PL061_IS, dev->saved_is);
    wr(dev, PL061_IBE, dev->saved_ibe);
    wr(dev, PL061_IEV, dev->saved_iev);
    wr(dev, PL061_IC, 0xffu);
    wr(dev, PL061_IE, dev->saved_ie);
    uint32_t dir = rd(dev, PL061_DIR) & 0xffu;
    uint32_t is = rd(dev, PL061_IS) & 0xffu;
    uint32_t ibe = rd(dev, PL061_IBE) & 0xffu;
    uint32_t iev = rd(dev, PL061_IEV) & 0xffu;
    uint32_t ie = rd(dev, PL061_IE) & 0xffu;
    uint32_t data = rd(dev, PL061_DATA) & dev->saved_dir;
    return dir == dev->saved_dir && is == dev->saved_is && ibe == dev->saved_ibe && iev == dev->saved_iev &&
        ie == dev->saved_ie && data == (dev->saved_data & dev->saved_dir);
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

static bool ensure_qemu_pl061(void)
{
    if (qemu_gpio.initialized) { return true; }
    if (!gpio_board_name || !same(gpio_board_name, "qemu_virt") || !gpio_dtb || !mmu_dma_compatible()) { return false; }
    uint64_t base = 0, span = 0;
    unsigned intid = 0;
    if (!pl061_discover((const void *)gpio_dtb, 0x200000, &base, &span, &intid)) { return false; }
    const struct gpio_mmio io = {(void *)(uintptr_t)base, mmio_read32, mmio_write32};
    return pl061_init(&qemu_gpio, &io, base, intid);
}

void gpio_setup(const char *board, uintptr_t dtb)
{
    gpio_board_name = board;
    gpio_dtb = dtb;
    qemu_gpio = (struct pl061_device){0};
}

#ifdef OUROS_PI5
static bool rp1_obs_read32(void *context, uint32_t offset, uint32_t *out)
{
    *out = *(const volatile uint32_t *)((uintptr_t)context + offset);
    __asm__ volatile("dmb sy" ::: "memory");
    return true;
}
#endif

bool gpio_snapshot(struct gpio_status_snapshot *out)
{
    if (!out) { return false; }
    *out = (struct gpio_status_snapshot){0};
#ifdef OUROS_PI5
    if (gpio_board_name && (same(gpio_board_name, "rpi5") || same(gpio_board_name, "rpi5-header")) && gpio_dtb &&
        mmu_dma_compatible() && rp1_gpio_description((const void *)gpio_dtb, 0x200000)) {
        const struct xhci_observer bridge = {rp1_obs_read32, (void *)RP1_PCIE_BASE, 0x9310};
        const struct xhci_observer gpio = {rp1_obs_read32, (void *)RP1_GPIO_BASE, RP1_GPIO_SPAN};
        out->driver = "rp1-gpio";
        out->base = RP1_GPIO_BASE;
        out->pins = RP1_HEADER_GPIOS;
        out->ready = rp1_reachable(&bridge, RP1_GPIO_OFFSET + RP1_GPIO_SPAN - 1) == RP1_SNAPSHOT_OK;
        for (unsigned i = 0; out->ready && i < RP1_HEADER_GPIOS && i < GPIO_DEV_MAX_PINS; ++i) {
            struct rp1_gpio_snapshot s;
            if (!rp1_gpio_read(&gpio, i, &s)) { continue; }
            out->lines[i] =
                (struct gpio_pin_info){.pin = (uint8_t)i, .valid = true, .output = s.output_enable, .value = s.input};
        }
        return out->ready;
    }
#endif
    if (!ensure_qemu_pl061()) {
        out->driver = "none";
        return false;
    }
    uint32_t dir = rd(&qemu_gpio, PL061_DIR) & 0xffu;
    uint32_t data = rd(&qemu_gpio, PL061_DATA) & 0xffu;
    uint32_t is = rd(&qemu_gpio, PL061_IS) & 0xffu;
    uint32_t ibe = rd(&qemu_gpio, PL061_IBE) & 0xffu;
    uint32_t iev = rd(&qemu_gpio, PL061_IEV) & 0xffu;
    uint32_t ie = rd(&qemu_gpio, PL061_IE) & 0xffu;
    out->ready = true;
    out->irq_active = ie != 0;
    out->driver = "arm,pl061";
    out->base = qemu_gpio.base;
    out->intid = qemu_gpio.intid;
    out->pins = PL061_PINS;
    out->total_irqs = qemu_gpio.total_irqs;
    out->deferred_irqs = qemu_gpio.deferred_irqs;
    for (unsigned i = 0; i < PL061_PINS; ++i) {
        uint32_t m = 1u << i;
        uint8_t trig = GPIO_IRQ_NONE;
        if (ie & m) {
            if (is & m) {
                trig = (iev & m) ? GPIO_IRQ_LEVEL_HIGH : GPIO_IRQ_LEVEL_LOW;
            } else if (ibe & m) {
                trig = GPIO_IRQ_BOTH;
            } else {
                trig = (iev & m) ? GPIO_IRQ_RISING : GPIO_IRQ_FALLING;
            }
        }
        out->lines[i] = (struct gpio_pin_info){
            .pin = (uint8_t)i,
            .valid = true,
            .output = (dir & m) != 0,
            .value = (data & m) != 0,
            .irq_enabled = (ie & m) != 0,
            .trigger = trig,
            .irq_events = qemu_gpio.pin_events[i]};
    }
    return true;
}

int gpio_dev_ioctl(unsigned request, void *data, size_t bytes, bool privileged)
{
    if (!ensure_qemu_pl061()) { return -2; } /* FS_NOT_READY */
    if (request == UOS_IOCTL_GPIO_INFO) {
        if (!data || bytes != sizeof(struct uos_gpio_info)) { return -1; }
        struct uos_gpio_info info = {
            .pins = PL061_PINS,
            .irq_intid = qemu_gpio.intid,
            .base = qemu_gpio.base,
            .total_irqs = qemu_gpio.total_irqs,
            .dir_mask = rd(&qemu_gpio, PL061_DIR) & 0xffu,
            .data_mask = rd(&qemu_gpio, PL061_DATA) & 0xffu,
            .irq_mask = rd(&qemu_gpio, PL061_IE) & 0xffu};
        *(struct uos_gpio_info *)data = info;
        return 0;
    }
    if (!data || bytes != sizeof(struct uos_gpio_pin)) { return -1; }
    struct uos_gpio_pin *pin = data;
    if (pin->pin >= PL061_PINS) { return -1; }
    if (request == UOS_IOCTL_GPIO_READ) {
        bool v = false;
        if (!pl061_read_pin(&qemu_gpio, pin->pin, &v)) { return -2; }
        pin->value = v ? 1u : 0u;
        pin->flags = (rd(&qemu_gpio, PL061_DIR) & (1u << pin->pin)) ? UOS_GPIO_OUTPUT : 0u;
        pin->events = qemu_gpio.pin_events[pin->pin];
        return 0;
    }
    if (!privileged) { return -3; } /* FS_ACCESS */
    if (pin->pin == 3) { return -3; } /* Pin 3 is QEMU gpio-keys/poweroff. */
    const struct resource_range claim = {RESOURCE_GPIO, qemu_gpio.base, pin->pin, 1};
    unsigned ticket = resource_acquire("dev-gpio", &claim, 1);
    if (!ticket) { return -4; } /* FS_BUSY */
    int rc = 0;
    if (request == UOS_IOCTL_GPIO_CONFIG) {
        if (!pl061_config_pin(&qemu_gpio, pin->pin, (pin->flags & UOS_GPIO_OUTPUT) != 0, pin->value != 0)) { rc = -1; }
    } else if (request == UOS_IOCTL_GPIO_WRITE) {
        if (!(rd(&qemu_gpio, PL061_DIR) & (1u << pin->pin)) ||
            !pl061_config_pin(&qemu_gpio, pin->pin, true, pin->value != 0)) {
            rc = -1;
        }
    } else {
        rc = -5;
    }
    (void)resource_release(ticket);
    return rc;
}

static void pl061_deferred(void *context)
{
    struct pl061_device *dev = context;
    ++dev->deferred_irqs;
    if (irq_probe_state.active && (dev->last_mis & (1u << irq_probe_state.pin))) { ++irq_probe_state.seen; }
}

static void run_qemu_irq_test(unsigned pin)
{
    if (!ensure_qemu_pl061()) {
        console_write("PL061 GPIO controller unavailable in this device tree.\n");
        return;
    }
    if (!irq_timer_running()) {
        console_write("GPIO IRQ test requires irqinit and timerstart.\n");
        return;
    }
    if (pin >= PL061_PINS || pin == 3) {
        console_write("GPIO IRQ test requires a non-reserved PL061 pin (0..7, except 3).\n");
        return;
    }
    const struct resource_range claims[] = {
        {RESOURCE_MMIO, 0, qemu_gpio.base, PL061_REG_SPAN}, {RESOURCE_GPIO, qemu_gpio.base, pin, 1}};
    unsigned ticket = resource_acquire("pl061-irq-test", claims, 2);
    if (!ticket) {
        console_write("GPIO IRQ test refused: MMIO or pin claim unavailable.\n");
        return;
    }
    if (!pl061_init(&qemu_gpio, &qemu_gpio.io, qemu_gpio.base, qemu_gpio.intid)) {
        (void)resource_release(ticket);
        console_write("PL061 snapshot failed.\n");
        return;
    }
    struct irq_peripheral_route route = {0};
    if (!irq_peripheral_open(&route, "pl061-irq", qemu_gpio.intid, false, pl061_irq_ack, pl061_deferred, &qemu_gpio)) {
        (void)pl061_restore(&qemu_gpio);
        (void)resource_release(ticket);
        console_write("GPIO IRQ route unavailable.\n");
        return;
    }
    irq_probe_state.pin = pin;
    irq_probe_state.seen = 0;
    irq_probe_state.active = true;
    uint64_t before_irq = qemu_gpio.total_irqs, before_def = qemu_gpio.deferred_irqs;
    bool cur_high = false;
    (void)pl061_config_pin(&qemu_gpio, pin, false, false);
    bool armed = pl061_read_pin(&qemu_gpio, pin, &cur_high) &&
        pl061_config_irq(&qemu_gpio, pin, cur_high ? GPIO_IRQ_LEVEL_HIGH : GPIO_IRQ_LEVEL_LOW, true);
    if (armed) {
        uint64_t start = timer_ticks(), limit = timer_frequency() * 2;
        while (timer_ticks() - start < limit) {
            irq_run_deferred();
            if (irq_probe_state.seen && qemu_gpio.total_irqs > before_irq) { break; }
            cpu_yield_hint();
        }
    }
    irq_probe_state.active = false;
    (void)pl061_config_irq(&qemu_gpio, pin, GPIO_IRQ_NONE, false);
    bool restored = pl061_restore(&qemu_gpio);
    bool route_closed = irq_peripheral_close(&route, restored);
    bool claims_released = restored && route_closed && resource_release(ticket);
    uint64_t irqs = qemu_gpio.total_irqs - before_irq, defs = qemu_gpio.deferred_irqs - before_def;
    console_write("PL061 GPIO pin=");
    console_u64(pin);
    console_write(" intid=");
    console_u64(qemu_gpio.intid);
    console_write(" irqs=");
    console_u64(irqs);
    console_write(" deferred=");
    console_u64(defs);
    console_write("\n");
    console_write(
        armed && irqs == 1 && defs == 1 && claims_released
            ? "PASS: PL061 GPIO IRQ delivered and pin/route/claims restored.\n"
            : "FAIL: PL061 GPIO IRQ delivery or restoration failed.\n");
}

static bool parse_prefix(const char *line, const char *prefix, unsigned *arg, bool *has_arg)
{
    while (*prefix) {
        if (*line++ != *prefix++) { return false; }
    }
    *has_arg = false;
    if (!*line) { return true; }
    if (*line != ' ') { return false; }
    while (*line == ' ') { ++line; }
    if (!*line) { return true; }
    unsigned v = 0;
    while (*line >= '0' && *line <= '9') {
        v = v * 10u + (unsigned)(*line++ - '0');
        *has_arg = true;
    }
    return !*line && *has_arg && ((*arg = v), true);
}

bool gpio_command(const char *line, uintptr_t dtb, uintptr_t uart)
{
    (void)dtb;
    (void)uart;
    if (same(line, "gpiostatus")) {
        struct gpio_status_snapshot s;
        if (!gpio_snapshot(&s)) {
            console_write("GPIO controller unavailable.\n");
            return true;
        }
        console_write("GPIO controller=");
        console_write(s.driver);
        console_write(" base=");
        console_hex(s.base);
        console_write(" pins=");
        console_u64(s.pins);
        console_write(" intid=");
        console_u64(s.intid);
        console_write(" irqs=");
        console_u64(s.total_irqs);
        console_write(" deferred=");
        console_u64(s.deferred_irqs);
        console_write("\n");
        for (unsigned i = 0; i < s.pins && i < PL061_PINS; ++i) {
            if (!s.lines[i].valid) { continue; }
            console_write("  pin=");
            console_u64(i);
            console_write(s.lines[i].output ? " dir=out val=" : " dir=in val=");
            console_u64(s.lines[i].value);
            console_write(" ie=");
            console_u64(s.lines[i].irq_enabled);
            console_write(" events=");
            console_u64(s.lines[i].irq_events);
            console_write("\n");
        }
        return true;
    }
    unsigned pin = 0;
    bool has_arg = false;
    if (parse_prefix(line, "gpioirq", &pin, &has_arg)) {
        run_qemu_irq_test(has_arg ? pin : 0u);
        return true;
    }
    return false;
}
