#ifndef OS_GPIO_H
#define OS_GPIO_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum gpio_irq_trigger {
    GPIO_IRQ_NONE = 0,
    GPIO_IRQ_RISING,
    GPIO_IRQ_FALLING,
    GPIO_IRQ_BOTH,
    GPIO_IRQ_LEVEL_HIGH,
    GPIO_IRQ_LEVEL_LOW
};

enum { PL061_PINS = 8, PL061_REG_SPAN = 0x1000, GPIO_DEV_MAX_PINS = 28 };

struct gpio_mmio {
    void *context;
    uint32_t (*read32)(void *context, unsigned offset);
    void (*write32)(void *context, unsigned offset, uint32_t value);
};

struct pl061_device {
    struct gpio_mmio io;
    uint64_t base;
    unsigned intid;
    uint32_t saved_dir, saved_is, saved_ibe, saved_iev, saved_ie;
    uint8_t saved_data;
    uint32_t armed_mask, last_mis;
    uint32_t pin_events[PL061_PINS];
    uint64_t total_irqs, deferred_irqs;
    bool initialized, saved_valid;
};

struct gpio_pin_info {
    uint8_t pin;
    bool valid, output, value, irq_enabled;
    uint8_t trigger;
    uint32_t irq_events;
};

struct gpio_status_snapshot {
    bool ready, irq_active;
    const char *driver;
    uint64_t base;
    unsigned intid, pins;
    uint64_t total_irqs, deferred_irqs;
    struct gpio_pin_info lines[GPIO_DEV_MAX_PINS];
};

bool pl061_discover(const void *dtb, size_t bytes, uint64_t *base, uint64_t *span, unsigned *intid);
bool pl061_init(struct pl061_device *, const struct gpio_mmio *, uint64_t base, unsigned intid);
bool pl061_config_pin(struct pl061_device *, unsigned pin, bool output, bool value);
bool pl061_read_pin(const struct pl061_device *, unsigned pin, bool *value);
bool pl061_config_irq(struct pl061_device *, unsigned pin, enum gpio_irq_trigger, bool enable);
bool pl061_irq_ack(void *context);
bool pl061_restore(struct pl061_device *);

void gpio_setup(const char *board, uintptr_t dtb);
bool gpio_snapshot(struct gpio_status_snapshot *out);
int gpio_dev_ioctl(unsigned request, void *data, size_t bytes, bool privileged);
bool gpio_command(const char *line, uintptr_t dtb, uintptr_t uart);
#endif
