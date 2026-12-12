#ifndef OS_RP1_BUS_H
#define OS_RP1_BUS_H
#include "rp1_probe.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum rp1_bus_kind { RP1_BUS_I2C=0, RP1_BUS_SPI, RP1_BUS_PWM };
enum rp1_bus_result {
    RP1_BUS_OK=0,
    RP1_BUS_ARG,
    RP1_BUS_BUSY,
    RP1_BUS_TIMEOUT,
    RP1_BUS_ABORT,
    RP1_BUS_IO,
    RP1_BUS_RESTORE
};

enum rp1_gpio_irq_trigger {
    RP1_GPIO_IRQ_LEVEL_LOW=0,
    RP1_GPIO_IRQ_LEVEL_HIGH=1,
    RP1_GPIO_IRQ_EDGE_LOW=2,
    RP1_GPIO_IRQ_EDGE_HIGH=3
};

struct rp1_bus_desc {
    enum rp1_bus_kind kind;
    char path[DT_PATH_CAPACITY];
    uint64_t cpu_base,bytes;
    uint32_t offset;
    unsigned irq_line;
    bool enabled;
};

struct rp1_bus_io {
    void *context;
    bool (*read32)(void *context,uint32_t offset,uint32_t *out);
    bool (*write32)(void *context,uint32_t offset,uint32_t value);
    uint64_t (*ticks)(void *context);
    uint64_t hz;
};

struct rp1_pwm_saved {
    uint32_t global_ctrl,chan_ctrl,range,phase,duty;
    bool valid;
};

bool rp1_bus_discover(const void *dtb,size_t bytes,enum rp1_bus_kind,unsigned instance,struct rp1_bus_desc *out);
bool rp1_bus_live_range(const struct rp1_bus_desc *,uint64_t *first,uint32_t *last_offset);
enum rp1_gpio_result rp1_gpio_irq_self_test(const struct xhci_observer *gpio,
                                            bool (*write)(void *,uint32_t,uint32_t),
                                            unsigned pin,struct rp1_gpio_sample *sample);

enum rp1_bus_result rp1_i2c_xfer(const struct rp1_bus_io *io,uint16_t addr7,
                                 const uint8_t *tx,size_t tx_len,
                                 uint8_t *rx,size_t rx_len,uint32_t *abort_source);
enum rp1_bus_result rp1_spi_xfer(const struct rp1_bus_io *io,unsigned mode,uint16_t divider,
                                 unsigned cs,bool loopback,
                                 const uint8_t *tx,uint8_t *rx,size_t len);
enum rp1_bus_result rp1_pwm_configure(const struct rp1_bus_io *io,unsigned channel,
                                      uint32_t range,uint32_t duty,
                                      struct rp1_pwm_saved *saved);
enum rp1_bus_result rp1_pwm_restore(const struct rp1_bus_io *io,unsigned channel,
                                    const struct rp1_pwm_saved *saved);
const char *rp1_bus_error(enum rp1_bus_result);
bool rp1_bus_command(const char *line,uintptr_t dtb,uintptr_t uart);
#endif
